"""llama2.c checkpoints and tokenizers, and the float reference forward pass.

Reads Karpathy's legacy llama2.c checkpoint format (stories260K/15M/42M/110M
from huggingface.co/karpathy/tinyllamas) and tokenizer.bin / tok512.bin.
The float model is the yardstick for the integer pipeline (intmodel.py).
"""
from __future__ import annotations

import struct
from dataclasses import dataclass
from pathlib import Path

import numpy as np


@dataclass
class Config:
    dim: int
    hidden: int
    n_layers: int
    n_heads: int
    n_kv_heads: int
    vocab: int
    seq_len: int
    shared: bool
    rope_theta: float = 10000.0  # RoPE base: 10000 for llama2.c, 100000 for SmolLM2

    @property
    def head_size(self) -> int:
        return self.dim // self.n_heads

    @property
    def kv_dim(self) -> int:
        return self.head_size * self.n_kv_heads


@dataclass
class Weights:
    emb: np.ndarray        # vocab x dim
    rms_att: np.ndarray    # L x dim
    wq: np.ndarray         # L x dim x dim      (out x in)
    wk: np.ndarray         # L x kv_dim x dim
    wv: np.ndarray         # L x kv_dim x dim
    wo: np.ndarray         # L x dim x dim
    rms_ffn: np.ndarray    # L x dim
    w1: np.ndarray         # L x hidden x dim
    w2: np.ndarray         # L x dim x hidden
    w3: np.ndarray         # L x hidden x dim
    rms_final: np.ndarray  # dim
    wcls: np.ndarray       # vocab x dim (the embedding when shared)


def load_checkpoint(path: str | Path) -> tuple[Config, Weights]:
    raw = Path(path).read_bytes()
    dim, hidden, n_layers, n_heads, n_kv_heads, vocab, seq_len = struct.unpack_from("<7i", raw, 0)
    cfg = Config(dim, hidden, n_layers, n_heads, n_kv_heads, abs(vocab), seq_len, vocab > 0)
    f = np.frombuffer(raw, dtype="<f4", offset=28)
    pos = 0

    def take(*shape: int) -> np.ndarray:
        nonlocal pos
        n = int(np.prod(shape))
        a = f[pos:pos + n].reshape(shape).astype(np.float32)
        pos += n
        return a

    L, D, H, V, KV, HS = n_layers, dim, hidden, cfg.vocab, cfg.kv_dim, cfg.head_size
    emb = take(V, D)
    rms_att = take(L, D)
    wq = take(L, D, D)
    wk = take(L, KV, D)
    wv = take(L, KV, D)
    wo = take(L, D, D)
    rms_ffn = take(L, D)
    w1 = take(L, H, D)
    w2 = take(L, D, H)
    w3 = take(L, H, D)
    rms_final = take(D)
    take(seq_len, HS // 2)  # freq_cis_real (legacy; RoPE is recomputed)
    take(seq_len, HS // 2)  # freq_cis_imag
    wcls = emb if cfg.shared else take(V, D)
    return cfg, Weights(emb, rms_att, wq, wk, wv, wo, rms_ffn, w1, w2, w3, rms_final, wcls)


@dataclass
class Tokenizer:
    pieces: list[bytes]   # decoded bytes of each token (raw-byte tokens <0xXX> resolved)
    raw: list[bytes]      # the piece strings as stored
    scores: list[float]

    BOS = 1
    EOS = 2

    def decode(self, prev: int, tok: int) -> bytes:
        b = self.pieces[tok]
        if prev == self.BOS and b.startswith(b" "):
            b = b[1:]
        return b

    def encode(self, text: str, bos: bool = True) -> list[int]:
        """llama2.c's BPE: start from characters (with a leading space), merge best-scored pairs."""
        lookup = {p: i for i, p in enumerate(self.raw)}
        toks: list[int] = []
        if text:
            text = " " + text
        for ch in text:
            b = ch.encode("utf-8")
            if b in lookup:
                toks.append(lookup[b])
            else:
                toks += [x + 3 for x in b]  # byte fallback: <0x00> is id 3
        while True:
            best, best_i, best_id = -1e10, -1, -1
            for i in range(len(toks) - 1):
                merged = self.raw[toks[i]] + self.raw[toks[i + 1]]
                j = lookup.get(merged)
                if j is not None and self.scores[j] > best:
                    best, best_i, best_id = self.scores[j], i, j
            if best_i < 0:
                break
            toks[best_i:best_i + 2] = [best_id]
        return ([self.BOS] if bos else []) + toks


def load_tokenizer(path: str | Path, vocab: int) -> Tokenizer:
    raw = Path(path).read_bytes()
    pos = 4  # max_token_length
    pieces, raws, scores = [], [], []
    for _ in range(vocab):
        score, n = struct.unpack_from("<fi", raw, pos)
        pos += 8
        s = raw[pos:pos + n]
        pos += n
        raws.append(s)
        scores.append(score)
        if len(s) == 6 and s.startswith(b"<0x") and s.endswith(b">"):
            pieces.append(bytes([int(s[3:5], 16)]))
        else:
            pieces.append(s)
    return Tokenizer(pieces, raws, scores)


class FloatModel:
    """llama2.c's forward pass in float32 (run.c), one token at a time."""

    def __init__(self, cfg: Config, w: Weights):
        self.c, self.w = cfg, w
        self.k = np.zeros((cfg.n_layers, cfg.seq_len, cfg.kv_dim), np.float32)
        self.v = np.zeros((cfg.n_layers, cfg.seq_len, cfg.kv_dim), np.float32)

    @staticmethod
    def rmsnorm(x: np.ndarray, g: np.ndarray) -> np.ndarray:
        return x / np.sqrt(np.mean(x * x) + 1e-5) * g

    def rope(self, v: np.ndarray, pos: int) -> np.ndarray:
        hs = self.c.head_size
        out = v.copy()
        for i in range(0, v.shape[0], 2):
            hd = i % hs
            ang = pos * (1.0 / (self.c.rope_theta ** (hd / hs)))
            c, s = np.cos(ang), np.sin(ang)
            out[i] = v[i] * c - v[i + 1] * s
            out[i + 1] = v[i] * s + v[i + 1] * c
        return out

    def forward(self, tok: int, pos: int) -> np.ndarray:
        c, w = self.c, self.w
        hs, kvmul = c.head_size, c.n_heads // c.n_kv_heads
        x = w.emb[tok].copy()
        for l in range(c.n_layers):
            xb = self.rmsnorm(x, w.rms_att[l])
            q = self.rope(w.wq[l] @ xb, pos)
            self.k[l, pos] = self.rope(w.wk[l] @ xb, pos)
            self.v[l, pos] = w.wv[l] @ xb
            out = np.zeros(c.dim, np.float32)
            for h in range(c.n_heads):
                kh = h // kvmul
                qh = q[h * hs:(h + 1) * hs]
                K = self.k[l, :pos + 1, kh * hs:(kh + 1) * hs]
                V = self.v[l, :pos + 1, kh * hs:(kh + 1) * hs]
                s = K @ qh / np.sqrt(hs)
                p = np.exp(s - s.max())
                p /= p.sum()
                out[h * hs:(h + 1) * hs] = p @ V
            x = x + w.wo[l] @ out
            xb = self.rmsnorm(x, w.rms_ffn[l])
            h1, h3 = w.w1[l] @ xb, w.w3[l] @ xb
            x = x + w.w2[l] @ (h1 / (1.0 + np.exp(-h1)) * h3)
        return w.wcls @ self.rmsnorm(x, w.rms_final)
