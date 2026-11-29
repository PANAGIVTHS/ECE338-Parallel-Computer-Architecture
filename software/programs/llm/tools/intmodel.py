"""The integer-only LLM pipeline: the weights format and a bit-exact reference.

Every operation here is the one the GPU kernels compute (llm.c), with the same
shifts, rounding, tables and divisions, so each kernel output can be compared
word for word. Formats:

  hidden state, q/k/v, attention output, FFN values ... int32 Q16
  matrix inputs ... int8, with a vector scale s = s_m * 2^-s_x (s_m in [2^30, 2^31))
  weights ... int8 per row, with a row scale wm[r] * 2^-Ew (Ew per matrix)
  RMSNorm gains ... int32 Q12;  RoPE cos/sin ... Q14;  exp2/sigmoid tables ... Q16

Divisions only ever use values that are the same in every lane (a vector's
max, its sum of squares, a softmax sum), never per-element ones.
"""
from __future__ import annotations

import math
import struct
from dataclasses import dataclass
from pathlib import Path

import numpy as np

MAGIC = 0x514D4C4C  # "LLMQ"
VERSION = 2
HEADER_WORDS = 64
ALIGN = 128         # one DDR burst group
G_FRAC = 12         # RMSNorm gains
ROPE_FRAC = 14
LOG2E_Q16 = round(math.log2(math.e) * 65536)   # 94548
EPS_Q32 = round(1e-5 * 2 ** 32)                # RMSNorm epsilon in Q32 (x^2 of Q16)
I32 = (-(1 << 31), (1 << 31) - 1)

# Header word indices
H_MAGIC, H_VERSION, H_DIM, H_HIDDEN, H_HIDDEN_PAD, H_LAYERS, H_HEADS, H_KV_HEADS, H_VOCAB, H_SEQ, \
    H_HEAD_SIZE, H_KV_DIM, H_N_MATS, H_MAT_TABLE, H_RMS_TABLE, H_ROPE, H_EXP, H_SIG, H_TOK, H_TOK_BYTES, \
    H_FILE_SIZE, H_ISQ, H_LOG2E, H_EPS, H_G_FRAC, H_ROPE_FRAC, H_BOS, H_EOS, H_CHAT, H_CHAT_BYTES = range(30)
CHAT_MAGIC = 0x54414843  # "CHAT"

MAT_WORDS = 8  # q_off, s_off, rows, rows_pad, cols, cols_pad, Ew, 0
MATS_PER_LAYER = 7  # wq wk wv wo w1 w2 w3 (matrix 0 is the embedding / classifier)
WQ, WK, WV, WO, W1, W2, W3 = range(7)


def check32(a, what: str):
    lo, hi = int(np.min(a)), int(np.max(a))
    if lo < I32[0] or hi > I32[1]:
        raise OverflowError(f"{what} leaves int32: [{lo}, {hi}]")
    return a


def rsr(v, s: int):
    """Round-to-nearest arithmetic right shift (left shift when s <= 0)."""
    if s <= 0:
        return v << (-s)
    return (v + (1 << (s - 1))) >> s


def normalize(n: int, base: int) -> tuple[int, int]:
    """n * 2^-base as m * 2^-e with m in [2^30, 2^31); truncating, like the device."""
    if n <= 0:
        return 1 << 30, 0
    b = n.bit_length()
    if b > 31:
        return n >> (b - 31), base - (b - 31)
    return n << (31 - b), base + (31 - b)


def ceil_to(n: int, m: int) -> int:
    return (n + m - 1) // m * m


# ---------------------------------------------------------------------------------------------
# Tables (the device reads the same words from weights.bin)

def exp2_table() -> np.ndarray:
    return np.array([round(65536 * 2.0 ** (-i / 256)) for i in range(257)], np.int64)


def sigmoid_table() -> np.ndarray:
    return np.array([round(65536 / (1.0 + math.exp(-(-8.0 + i / 16)))) for i in range(257)], np.int64)


def rope_table(seq: int, hs: int, dim: int, theta: float = 10000.0) -> tuple[np.ndarray, np.ndarray]:
    """cos/sin per position and per pair p of a whole q vector (pair p rotates
    elements 2p, 2p+1 with frequency index (2p mod hs) / 2), so a kernel indexes
    it by pair without a per-lane modulo; the first kv_dim / 2 serve k."""
    j = (np.arange(dim // 2) * 2 % hs) // 2
    freq = 1.0 / (theta ** ((2 * j) / hs))
    ang = np.arange(seq)[:, None] * freq[None, :]
    one = 1 << ROPE_FRAC
    return np.round(np.cos(ang) * one).astype(np.int64), np.round(np.sin(ang) * one).astype(np.int64)


# ---------------------------------------------------------------------------------------------
# Operations (mirrors of the kernels)

def quantize(t: np.ndarray, sq: int | None = None):
    """int32 vector -> int8 vector and its scale (s_m, s_x).

    q = round(127 t / m) with m = max|t| and one uniform reciprocal R. The scale
    is s = m / (127 sq) after an RMSNorm (sq = rms in Q16), else m / (127 2^16).
    """
    m = int(np.max(np.abs(t)))
    if m == 0:
        return np.zeros(t.shape[0], np.int64), 1 << 30, 0
    R = (127 << 24) // m
    q = check32(t * R + (1 << 23), "quantize product") >> 24
    q = np.clip(q, -127, 127)
    if sq is not None:
        s_m, s_x = normalize((m << 32) // (127 * sq), 32)
    else:
        s_m, s_x = normalize((m << 32) // 127, 48)
    return q, s_m, s_x


def rmsnorm_quant(x: np.ndarray, g: np.ndarray):
    """RMSNorm with gain g (Q12), straight to int8: the 1/rms factor only moves the scale."""
    d = x.shape[0]
    ss = int(np.sum(x * x))
    u = ss // d + EPS_Q32
    sq = max(math.isqrt(u), 1)
    t = check32(rsr(x * g, G_FRAC), "x * gain")
    return quantize(t, sq)


def plain_quant(v: np.ndarray):
    return quantize(v)


def gemv(q_w: np.ndarray, wm: np.ndarray, ew: int, xq: np.ndarray, s_m: int, s_x: int) -> np.ndarray:
    """int8 W (rows x cols) times int8 x -> Q16: acc * (row scale * vector scale) * 2^16."""
    acc = q_w.astype(np.int64) @ xq
    check32(acc, "gemv accumulator")
    c = (wm * s_m) >> 31
    return check32(rsr(acc * c, ew + s_x - 47), "gemv output")


def rope(v: np.ndarray, cos_p: np.ndarray, sin_p: np.ndarray) -> np.ndarray:
    out = v.copy()
    a, b = v[0::2], v[1::2]
    n = a.shape[0]
    c, s = cos_p[:n], sin_p[:n]
    out[0::2] = check32(rsr(a * c - b * s, ROPE_FRAC), "rope")
    out[1::2] = check32(rsr(a * s + b * c, ROPE_FRAC), "rope")
    return out


def exp_neg(d: np.ndarray, table: np.ndarray) -> np.ndarray:
    """e^(-d) for d >= 0 in Q16, as 2^-(d log2 e): a shift and a table with linear steps."""
    y = rsr(d * LOG2E_Q16, 16)
    n = np.minimum(y >> 16, 31)
    f = y & 0xFFFF
    i, fr = f >> 8, f & 0xFF
    v = table[i] + (((table[i + 1] - table[i]) * fr) >> 8)
    return v >> n


def attention_head(qh: np.ndarray, K: np.ndarray, V: np.ndarray, isq: int, table: np.ndarray):
    """One head: scores, softmax and the weighted sum of V; also returns the weights (Q16)."""
    dot = K @ qh                                   # Q32, int64
    d16 = check32(rsr(dot, 16), "attention dot")
    score = check32(rsr(d16 * isq, 16), "attention score")
    dd = check32(score.max() - score, "attention max - score")
    e = exp_neg(dd, table)
    total = int(e.sum())
    R = (1 << 31) // total
    p = (e * R) >> 15
    out = check32(rsr(p @ V, 16), "attention output")
    return out, p


def swiglu(h1: np.ndarray, h3: np.ndarray, table: np.ndarray) -> np.ndarray:
    z = np.clip(h1 + (8 << 16), 0, (16 << 16) - 1)
    i, fr = z >> 12, z & 0xFFF
    sg = table[i] + (((table[i + 1] - table[i]) * fr) >> 12)
    silu = check32((h1 * sg) >> 16, "silu")
    return check32(rsr(silu * h3, 16), "swiglu")


# ---------------------------------------------------------------------------------------------
# Export

def quantize_matrix(w: np.ndarray):
    """Per-row int8: q = round(w / sw), sw = max|row| / 127 = wm * 2^-Ew."""
    amax = np.max(np.abs(w), axis=1).astype(np.float64)
    sw = amax / 127.0
    safe = np.where(sw > 0, sw, 1.0)
    q = np.clip(np.round(w / safe[:, None]), -127, 127).astype(np.int8)
    q[sw == 0] = 0
    ew = int(math.floor(math.log2((2 ** 31 - 1) / sw.max())))
    wm = np.round(sw * 2.0 ** ew).astype(np.int64)
    assert wm.max() <= 2 ** 31 - 1
    return q, wm, ew


def tile_matrix(q: np.ndarray, rows_pad: int, cols_pad: int) -> bytes:
    """Rows in blocks of 32 lanes; word j of every row of a block is consecutive, so
    one load by 32 lanes (each its own row, 4 columns) is one 128-byte burst."""
    r, c = q.shape
    p = np.zeros((rows_pad, cols_pad), np.int8)
    p[:r, :c] = q
    return p.reshape(rows_pad // 32, 32, cols_pad // 4, 4).transpose(0, 2, 1, 3).tobytes()


def untile_matrix(raw: bytes, rows: int, rows_pad: int, cols: int, cols_pad: int) -> np.ndarray:
    a = np.frombuffer(raw, np.int8).reshape(rows_pad // 32, cols_pad // 4, 32, 4)
    return a.transpose(0, 2, 1, 3).reshape(rows_pad, cols_pad)[:rows, :cols]


def export(cfg, w, tok, path: str | Path, chat: dict | None = None) -> dict:
    """Write weights.bin; returns quantization statistics. With chat (byte-level
    BPE models), a chat section: magic, merges, prefix and suffix counts, the
    byte -> token table (-1: no token), the merges (left, right, merged) in rank
    order, then the template's tokens before and after the question."""
    D, H, L, V, S = cfg.dim, cfg.hidden, cfg.n_layers, cfg.vocab, cfg.seq_len
    HS, KV = cfg.head_size, cfg.kv_dim
    Hp = ceil_to(H, 32)
    assert D % 32 == 0 and KV % 32 == 0 and V % 32 == 0, "dims must be multiples of 32"
    blob = bytearray(b"\0" * (HEADER_WORDS * 4))

    def put(data: bytes) -> int:
        while len(blob) % ALIGN:
            blob.append(0)
        off = len(blob)
        blob.extend(data)
        return off

    mats = [(w.wcls, V, D)]
    for l in range(L):
        mats += [(w.wq[l], D, D), (w.wk[l], KV, D), (w.wv[l], KV, D), (w.wo[l], D, D),
                 (w.w1[l], H, D), (w.w2[l], D, H), (w.w3[l], H, D)]
    table = []
    err = []
    for m, rows, cols in mats:
        q, wm, ew = quantize_matrix(m)
        rp, cp = ceil_to(rows, 32), ceil_to(cols, 32)
        q_off = put(tile_matrix(q, rp, cp))
        wmp = np.zeros(rp, np.int64)
        wmp[:rows] = wm
        s_off = put(wmp.astype("<i4").tobytes())
        table += [q_off, s_off, rows, rp, cols, cp, ew, 0]
        deq = q.astype(np.float64) * (wm.astype(np.float64) * 2.0 ** -ew)[:, None]
        err.append(float(np.abs(deq - m).max() / (np.abs(m).max() + 1e-30)))
    mat_off = put(np.array(table, "<u4").tobytes())

    def gq(g):
        a = np.round(np.asarray(g, np.float64) * (1 << G_FRAC)).astype(np.int64)
        assert np.abs(a).max() < 2 ** 19
        return a

    rms = []
    for l in range(L):
        rms.append(put(gq(w.rms_att[l]).astype("<i4").tobytes()))
        rms.append(put(gq(w.rms_ffn[l]).astype("<i4").tobytes()))
    rms.append(put(gq(w.rms_final).astype("<i4").tobytes()))
    rms_off = put(np.array(rms, "<u4").tobytes())
    cos, sin = rope_table(S, HS, D, getattr(cfg, "rope_theta", 10000.0))
    rope_off = put(np.stack([cos, sin], axis=2).astype("<i4").tobytes())   # [pos][pair][cos, sin]
    exp_off = put(exp2_table().astype("<i4").tobytes())
    sig_off = put(sigmoid_table().astype("<i4").tobytes())
    offs, data = [], bytearray()
    for p in tok.pieces:
        offs.append(len(data))
        data += p
    offs.append(len(data))
    tok_off = put(np.array(offs, "<u4").tobytes() + bytes(data))
    chat_off = chat_bytes = 0
    if chat is not None:
        words = [CHAT_MAGIC, len(chat["merges"]), len(chat["prefix"]), len(chat["suffix"])]
        words += list(chat["byte_id"])
        for m in chat["merges"]:
            words += list(m)
        words += list(chat["prefix"]) + list(chat["suffix"])
        sec = np.array(words, "<i8").astype("<u4").tobytes()
        chat_off, chat_bytes = put(sec), len(sec)
    while len(blob) % ALIGN:
        blob.append(0)

    hdr = [0] * HEADER_WORDS
    hdr[H_MAGIC], hdr[H_VERSION] = MAGIC, VERSION
    hdr[H_DIM], hdr[H_HIDDEN], hdr[H_HIDDEN_PAD], hdr[H_LAYERS] = D, H, Hp, L
    hdr[H_HEADS], hdr[H_KV_HEADS], hdr[H_VOCAB], hdr[H_SEQ] = cfg.n_heads, cfg.n_kv_heads, V, S
    hdr[H_HEAD_SIZE], hdr[H_KV_DIM], hdr[H_N_MATS], hdr[H_MAT_TABLE] = HS, KV, len(mats), mat_off
    hdr[H_RMS_TABLE], hdr[H_ROPE], hdr[H_EXP], hdr[H_SIG] = rms_off, rope_off, exp_off, sig_off
    hdr[H_TOK], hdr[H_TOK_BYTES], hdr[H_FILE_SIZE] = tok_off, len(offs) * 4 + len(data), len(blob)
    hdr[H_ISQ], hdr[H_LOG2E], hdr[H_EPS] = round(65536 / math.sqrt(HS)), LOG2E_Q16, EPS_Q32
    hdr[H_G_FRAC], hdr[H_ROPE_FRAC], hdr[H_BOS], hdr[H_EOS] = G_FRAC, ROPE_FRAC, 1, 2
    hdr[H_CHAT], hdr[H_CHAT_BYTES] = chat_off, chat_bytes
    blob[:HEADER_WORDS * 4] = struct.pack(f"<{HEADER_WORDS}I", *hdr)
    Path(path).write_bytes(bytes(blob))
    return {"bytes": len(blob), "matrices": len(mats), "max_rel_weight_error": max(err)}


# ---------------------------------------------------------------------------------------------
# The integer model, read back from weights.bin

@dataclass
class Matrix:
    q: np.ndarray   # rows x cols int64
    wm: np.ndarray  # rows int64
    ew: int


class IntModel:
    def __init__(self, path: str | Path):
        raw = Path(path).read_bytes()
        h = struct.unpack_from(f"<{HEADER_WORDS}I", raw, 0)
        assert h[H_MAGIC] == MAGIC and h[H_VERSION] == VERSION
        self.h = h
        self.D, self.H, self.L = h[H_DIM], h[H_HIDDEN], h[H_LAYERS]
        self.NH, self.NKV, self.V, self.S = h[H_HEADS], h[H_KV_HEADS], h[H_VOCAB], h[H_SEQ]
        self.HS, self.KV, self.isq = h[H_HEAD_SIZE], h[H_KV_DIM], h[H_ISQ]
        words = lambda off, n: np.frombuffer(raw, "<i4", n, off).astype(np.int64)  # noqa: E731
        mt = np.frombuffer(raw, "<u4", h[H_N_MATS] * MAT_WORDS, h[H_MAT_TABLE]).reshape(-1, MAT_WORDS)
        self.mats = []
        for q_off, s_off, rows, rp, cols, cp, ew, _ in mt.tolist():
            q = untile_matrix(raw[q_off:q_off + rp * cp], rows, rp, cols, cp).astype(np.int64)
            self.mats.append(Matrix(q, words(s_off, rows), ew))
        rt = np.frombuffer(raw, "<u4", 2 * self.L + 1, h[H_RMS_TABLE]).tolist()
        self.rms = [words(o, self.D) for o in rt]
        rope = words(h[H_ROPE], self.S * (self.D // 2) * 2).reshape(self.S, self.D // 2, 2)
        self.cos, self.sin = rope[:, :, 0], rope[:, :, 1]
        self.exp_t, self.sig_t = words(h[H_EXP], 257), words(h[H_SIG], 257)
        offs = np.frombuffer(raw, "<u4", self.V + 1, h[H_TOK]).tolist()
        base = h[H_TOK] + 4 * (self.V + 1)
        self.pieces = [raw[base + offs[i]:base + offs[i + 1]] for i in range(self.V)]
        self.reset()

    def reset(self):
        self.kc = np.zeros((self.L, self.S, self.KV), np.int64)
        self.vc = np.zeros((self.L, self.S, self.KV), np.int64)
        self.trace: dict[str, np.ndarray] = {}

    def mat(self, l: int | None, k: int) -> Matrix:
        return self.mats[0] if l is None else self.mats[1 + l * MATS_PER_LAYER + k]

    def mv(self, m: Matrix, xq, s_m, s_x):
        return gemv(m.q, m.wm, m.ew, xq, s_m, s_x)

    def embed(self, tok: int) -> np.ndarray:
        m = self.mats[0]
        c = (m.wm[tok] * (1 << 30)) >> 31
        return check32(rsr(m.q[tok] * c, m.ew + 30 - 47), "embedding")

    def forward(self, tok: int, pos: int, keep: bool = False) -> np.ndarray:
        """One token. With keep, self.trace gets every intermediate buffer, in
        the order and with the names the device trace uses (host.c)."""
        hs, kvmul = self.HS, self.NH // self.NKV
        tr = self.trace = {} if keep else {}

        def rec(name, *vals):
            if keep:
                tr[name] = np.array(np.concatenate([np.atleast_1d(np.asarray(v, np.int64)) for v in vals]))

        x = self.embed(tok)
        rec("embed", x)
        for l in range(self.L):
            xq, sm, sx = rmsnorm_quant(x, self.rms[2 * l])
            rec(f"L{l}.norm_att", xq, sm, sx)
            q = rope(self.mv(self.mat(l, WQ), xq, sm, sx), self.cos[pos], self.sin[pos])
            k = rope(self.mv(self.mat(l, WK), xq, sm, sx), self.cos[pos], self.sin[pos])
            v = self.mv(self.mat(l, WV), xq, sm, sx)
            rec(f"L{l}.q", q)
            rec(f"L{l}.k", k)
            rec(f"L{l}.v", v)
            self.kc[l, pos], self.vc[l, pos] = k, v
            att = np.zeros(self.D, np.int64)
            for h in range(self.NH):
                kh = h // kvmul
                sl, ks = slice(h * hs, (h + 1) * hs), slice(kh * hs, (kh + 1) * hs)
                att[sl], _ = attention_head(q[sl], self.kc[l, :pos + 1, ks], self.vc[l, :pos + 1, ks],
                                            self.isq, self.exp_t)
            rec(f"L{l}.att", att)
            aq, sm, sx = plain_quant(att)
            rec(f"L{l}.quant_att", aq, sm, sx)
            x = check32(x + self.mv(self.mat(l, WO), aq, sm, sx), "residual")
            rec(f"L{l}.x_att", x)
            xq, sm, sx = rmsnorm_quant(x, self.rms[2 * l + 1])
            rec(f"L{l}.norm_ffn", xq, sm, sx)
            h1 = self.mv(self.mat(l, W1), xq, sm, sx)
            h3 = self.mv(self.mat(l, W3), xq, sm, sx)
            rec(f"L{l}.h1", h1)
            rec(f"L{l}.h3", h3)
            g = swiglu(h1, h3, self.sig_t)
            rec(f"L{l}.swiglu", g)
            gq, sm, sx = plain_quant(g)
            rec(f"L{l}.quant_ffn", gq, sm, sx)
            x = check32(x + self.mv(self.mat(l, W2), gq, sm, sx), "residual")
            rec(f"L{l}.x_ffn", x)
        xq, sm, sx = rmsnorm_quant(x, self.rms[2 * self.L])
        rec("norm_final", xq, sm, sx)
        logits = self.mv(self.mats[0], xq, sm, sx)
        rec("logits", logits)
        rec("token", int(np.argmax(logits)))
        return logits
