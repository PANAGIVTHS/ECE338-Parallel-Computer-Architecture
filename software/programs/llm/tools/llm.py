#!/usr/bin/env python3
"""Export a llama2.c model for the GPGPU and run the float and integer references.

  llm.py export  <checkpoint.bin> <tokenizer.bin> <weights.bin>
  llm.py generate <weights.bin> [--float <checkpoint.bin> <tokenizer.bin>] [-n N] [-p PROMPT]
  llm.py compare  <checkpoint.bin> <tokenizer.bin> <weights.bin> [-n N]
  llm.py check    <weights.bin> <trace.bin>
  llm.py checksum <weights.bin>     (what host.c prints for the weights in memory)

`compare` runs the float model greedily, feeds the same tokens to the integer
model, and reports how often their next-token choices agree and how far the
logits are apart; then it lets the integer model write its own story.
"""
from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import llama2c  # noqa: E402
import intmodel  # noqa: E402


def greedy(model_forward, prompt: list[int], n: int, seq: int, eos: int = 2) -> list[int]:
    toks = list(prompt)
    pos = 0
    logits = None
    while len(toks) < min(n + len(prompt), seq):
        logits = model_forward(toks[pos], pos)
        pos += 1
        if pos < len(toks):
            continue
        nxt = int(np.argmax(logits))
        if nxt in (eos, 1):
            break
        toks.append(nxt)
    return toks


def text(pieces_decode, toks: list[int]) -> str:
    out = b""
    for prev, t in zip(toks, toks[1:]):
        out += pieces_decode(prev, t)
    return out.decode("utf-8", errors="replace")


def tokenizer_for(ckpt: str, tokpath: str):
    cfg, w = llama2c.load_checkpoint(ckpt)
    return cfg, w, llama2c.load_tokenizer(tokpath, cfg.vocab)


def cmd_export(a):
    cfg, w, tok = tokenizer_for(a.checkpoint, a.tokenizer)
    stats = intmodel.export(cfg, w, tok, a.out)
    print(f"{a.out}: {stats['bytes']:,} bytes, {stats['matrices']} matrices, "
          f"dim {cfg.dim}, hidden {cfg.hidden}, {cfg.n_layers} layers, {cfg.n_heads} heads "
          f"({cfg.n_kv_heads} kv), vocab {cfg.vocab}, seq {cfg.seq_len}; "
          f"max weight error {stats['max_rel_weight_error']:.4f} of the matrix max")


def cmd_generate(a):
    m = intmodel.IntModel(a.weights)
    tok = llama2c.Tokenizer(m.pieces, m.pieces, [0.0] * m.V)
    prompt = [1]
    if a.prompt:
        _, _, t = tokenizer_for(*a.float) if a.float else (None, None, None)
        if t is None:
            sys.exit("--prompt needs --float <checkpoint> <tokenizer> for the BPE scores")
        prompt = t.encode(a.prompt)
    t0 = time.time()
    toks = greedy(m.forward, prompt, a.n, m.S)
    dt = time.time() - t0
    print(text(tok.decode, toks))
    print(f"[integer model: {len(toks) - len(prompt)} tokens in {dt:.1f} s]", file=sys.stderr)


def cmd_compare(a):
    cfg, w, tok = tokenizer_for(a.checkpoint, a.tokenizer)
    fm = llama2c.FloatModel(cfg, w)
    im = intmodel.IntModel(a.weights)
    toks = greedy(fm.forward, [1], a.n, cfg.seq_len)
    fm = llama2c.FloatModel(cfg, w)
    agree, cos, maxerr = 0, [], []
    for pos, t in enumerate(toks[:-1]):
        lf = fm.forward(t, pos)
        li = im.forward(t, pos) / 65536.0
        agree += int(np.argmax(li) == np.argmax(lf))
        cos.append(float(lf @ li / (np.linalg.norm(lf) * np.linalg.norm(li) + 1e-30)))
        maxerr.append(float(np.abs(lf - li).max() / (np.abs(lf).max() + 1e-30)))
    n = len(toks) - 1
    print("float model, greedy:")
    print("  " + text(tok.decode, toks).replace("\n", "\n  "))
    print(f"integer model on the same {n} positions: next token agrees {agree}/{n} "
          f"({100 * agree / n:.1f} %), logit cosine min {min(cos):.5f} mean {np.mean(cos):.5f}, "
          f"max error {max(maxerr):.4f} of the logit range")
    im.reset()
    own = greedy(im.forward, [1], a.n, cfg.seq_len)
    print("integer model, greedy on its own:")
    print("  " + text(tok.decode, own).replace("\n", "\n  "))
    same = sum(1 for x, y in zip(toks, own) if x == y)
    print(f"identical prefix: {next((i for i, (x, y) in enumerate(zip(toks, own)) if x != y), min(len(toks), len(own)))} tokens; "
          f"{same} of {min(len(toks), len(own))} tokens equal")


def read_trace(path: str):
    """trace.bin from host.c: records of a 32-byte name, a word count and int32 words."""
    raw = Path(path).read_bytes()
    out, pos = [], 0
    while pos < len(raw):
        name = raw[pos:pos + 32].split(b"\0")[0].decode()
        n = int.from_bytes(raw[pos + 32:pos + 36], "little")
        out.append((name, np.frombuffer(raw, "<i4", n, pos + 36).astype(np.int64)))
        pos += 36 + 4 * n
    return out


def cmd_check(a):
    """Every buffer the GPU traced must equal the integer reference, word for word."""
    m = intmodel.IntModel(a.weights)
    recs = read_trace(a.trace)
    tok, pos, i, checked = 1, 0, 0, 0
    while i < len(recs):
        m.forward(tok, pos, keep=True)
        want = m.trace
        while i < len(recs):
            name, got = recs[i]
            i += 1
            ref = want.get(name)
            if ref is None:
                sys.exit(f"token {pos}: the reference has no buffer {name!r}")
            if got.shape != ref.shape or not np.array_equal(got, ref):
                bad = np.nonzero(got != ref)[0] if got.shape == ref.shape else []
                where = f"{len(bad)} of {ref.shape[0]} words differ, first at [{bad[0]}]: GPU {got[bad[0]]}, " \
                        f"reference {ref[bad[0]]}" if len(bad) else f"length {got.shape[0]} vs {ref.shape[0]}"
                print(f"MISMATCH at token {pos} in {name}: {where}")
                sys.exit(1)
            checked += 1
            if name == "token":
                tok = int(got[0])
                break
        pos += 1
    print(f"OK: {checked} buffers of {pos} tokens equal the integer reference word for word")


def cmd_checksum(a):
    w = np.frombuffer(Path(a.weights).read_bytes(), "<u4")
    h = 0
    for x in w.tolist():
        h = (((h << 5) | (h >> 27)) & 0xFFFFFFFF) ^ x
    print(f"weights checksum 0x{h:08x} ({4 * len(w)} bytes)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("export")
    e.add_argument("checkpoint")
    e.add_argument("tokenizer")
    e.add_argument("out")
    g = sub.add_parser("generate")
    g.add_argument("weights")
    g.add_argument("--float", nargs=2, metavar=("CHECKPOINT", "TOKENIZER"))
    g.add_argument("-n", type=int, default=200)
    g.add_argument("-p", "--prompt", default="")
    c = sub.add_parser("compare")
    c.add_argument("checkpoint")
    c.add_argument("tokenizer")
    c.add_argument("weights")
    c.add_argument("-n", type=int, default=200)
    k = sub.add_parser("check")
    k.add_argument("weights")
    k.add_argument("trace")
    cs = sub.add_parser("checksum")
    cs.add_argument("weights")
    a = ap.parse_args()
    {"export": cmd_export, "generate": cmd_generate, "compare": cmd_compare, "check": cmd_check,
     "checksum": cmd_checksum}[a.cmd](a)


if __name__ == "__main__":
    main()
