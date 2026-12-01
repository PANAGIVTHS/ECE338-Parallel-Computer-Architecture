#!/usr/bin/env python3
"""Byte-level BPE encoding (GPT-2 style, SmolLM2), written the way host.c does it.

The model's tokenizer: individual digits, then GPT-2's split
  's|'t|'re|'ve|'m|'ll|'d| ?\\p{L}+| ?\\p{N}+| ?[^\\s\\p{L}\\p{N}]+|\\s+(?!\\S)|\\s+
then BPE merges in rank order on each piece's bytes. Only ASCII is classified
(a byte >= 128 counts as a letter), which is what a question typed on the
board's console contains.

  bpe.py test <model dir>    compare with `tokenizers` on many strings
"""
from __future__ import annotations

import sys
from pathlib import Path


def is_letter(c: int) -> bool:
    return 65 <= c <= 90 or 97 <= c <= 122 or c >= 128


def is_digit(c: int) -> bool:
    return 48 <= c <= 57


def is_space(c: int) -> bool:
    return c in (9, 10, 11, 12, 13, 32)


def pretokenize(text: bytes) -> list[bytes]:
    # Digits: every digit is a piece of its own; the runs between them are split by the pattern
    out: list[bytes] = []
    run_start = 0
    for i, c in enumerate(text + b"0"):
        if i == len(text) or is_digit(c):
            out += split(text[run_start:i])
            if i < len(text):
                out.append(text[i:i + 1])
            run_start = i + 1
    return out


def split(s: bytes) -> list[bytes]:
    out, i, n = [], 0, len(s)
    while i < n:
        c = s[i]
        # 's 't 're 've 'm 'll 'd
        if c == 39:
            for suf in (b"s", b"t", b"re", b"ve", b"m", b"ll", b"d"):
                if s[i + 1:i + 1 + len(suf)] == suf:
                    out.append(s[i:i + 1 + len(suf)])
                    i += 1 + len(suf)
                    break
            else:
                suf = None
            if suf is not None:
                continue
        j = i + 1 if c == 32 and i + 1 < n else i  # " ?" before a class
        if j < n and is_letter(s[j]):
            k = j
            while k < n and is_letter(s[k]):
                k += 1
            out.append(s[i:k])
            i = k
            continue
        if j < n and is_digit(s[j]):
            k = j
            while k < n and is_digit(s[k]):
                k += 1
            out.append(s[i:k])
            i = k
            continue
        if j < n and not is_space(s[j]) and not is_letter(s[j]) and not is_digit(s[j]):
            k = j
            while k < n and not is_space(s[k]) and not is_letter(s[k]) and not is_digit(s[k]):
                k += 1
            out.append(s[i:k])
            i = k
            continue
        # \s+(?!\S) then \s+: a run of whitespace, less its last character when a
        # non-space follows (that one starts the next piece as " ?")
        k = i
        while k < n and is_space(s[k]):
            k += 1
        if k < n and k - i > 1:
            k -= 1
        out.append(s[i:k])
        i = k
    return out


class Encoder:
    def __init__(self, byte_id: list[int], merges: list[tuple[int, int, int]]):
        self.byte_id = byte_id
        self.rank = {(a, b): (r, m) for r, (a, b, m) in enumerate(merges)}

    def encode_piece(self, piece: bytes) -> list[int]:
        ids = [self.byte_id[b] for b in piece if self.byte_id[b] >= 0]
        while len(ids) > 1:
            best, at = None, -1
            for i in range(len(ids) - 1):
                r = self.rank.get((ids[i], ids[i + 1]))
                if r is not None and (best is None or r[0] < best[0]):
                    best, at = r, i
            if best is None:
                break
            ids[at:at + 2] = [best[1]]
        return ids

    def encode(self, text: str) -> list[int]:
        return [t for p in pretokenize(text.encode()) for t in self.encode_piece(p)]


def tables(model_dir: str):
    """byte -> token id, and the merges as (left id, right id, merged id) in rank order."""
    import json
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from hf import byte_decoder
    t = json.loads((Path(model_dir) / "tokenizer.json").read_text())
    vocab = t["model"]["vocab"]
    enc = {b: ch for ch, b in byte_decoder().items()}
    byte_id = [vocab.get(enc[b], -1) for b in range(256)]  # a few control bytes have no token
    merges = []
    for m in t["model"]["merges"]:
        a, b = m.split(" ") if isinstance(m, str) else m
        merges.append((vocab[a], vocab[b], vocab[a + b]))
    return byte_id, merges


def main():
    if len(sys.argv) < 3 or sys.argv[1] != "test":
        sys.exit(__doc__)
    from tokenizers import Tokenizer
    tk = Tokenizer.from_file(str(Path(sys.argv[2]) / "tokenizer.json"))
    enc = Encoder(*tables(sys.argv[2]))
    tests = ["What is the capital of France?", "Explain what a GPU is in one sentence.",
             "Write a haiku about the ocean.", "Hello,  world!!  It's 2026; we're at 40 MHz.",
             "  leading spaces", "trailing   ", "tabs\tand\nnewlines\n\n  x", "don't I'll you've they'd",
             "a1b22c333", "x = (y + 3) * 4.5e-7", "C++/Rust & Python's `print()` -- ok?", "",
             "The quick brown fox jumps over the lazy dog. " * 3, "e-mail: a.b@c.d, #hashtag, 50% off!!!",
             "Who wrote 'Hamlet'?", "multi\n\nline\n text \n", "'quoted' 'S 'LL", "UPPER lower MiXeD"]
    bad = 0
    for s in tests:
        want = tk.encode(s, add_special_tokens=False).ids
        got = enc.encode(s)
        if got != want:
            bad += 1
            print(f"DIFF {s!r}\n  tokenizers {want}\n  ours       {got}")
    print(f"{len(tests) - bad}/{len(tests)} strings encode the same as tokenizers")


if __name__ == "__main__":
    main()
