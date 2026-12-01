#!/usr/bin/env python3
"""Mockup of the planned HDMI display (1280 x 720), drawn the way the GPU
renderer would: an 8x16 bitmap font at x1/x2/x4, panels on 32-pixel tile
columns, bars and an attention heat map. Uses the integer model's real text,
top-5 and attention.   mockup.py <weights.bin> <font.psf[u][.gz]> <out.png> [tokens]"""
import gzip
import math
import sys
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import intmodel  # noqa: E402

W, H = 1280, 720


def load_psf(path):
    raw = Path(path).read_bytes()
    if raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    if raw[:2] == b"\x36\x04":
        h = raw[3]
        return [raw[4 + i * h:4 + (i + 1) * h] for i in range(256)], 8, h
    hdr = np.frombuffer(raw[:32], "<u4")
    off, n, size, hh, ww = hdr[2], hdr[4], hdr[5], hdr[6], hdr[7]
    return [raw[off + i * size:off + (i + 1) * size] for i in range(n)], ww, hh


class Screen:
    def __init__(self, font):
        self.px = np.zeros((H, W, 3), np.uint8)
        self.glyphs, self.fw, self.fh = font
        y = np.arange(H)[:, None]
        # background: deep navy with a faint vertical gradient and scanlines
        base = np.array([10, 12, 28]) + (y / H) * np.array([8, 4, 18])
        self.px[:] = (base * (1 - 0.18 * (y % 2))).astype(np.uint8)[:, None, :] if False else base.astype(np.uint8)[:, None, :]

    def rect(self, x, y, w, h, c):
        self.px[y:y + h, x:x + w] = c

    def text(self, x, y, s, scale, color, grad=None, bg=None):
        for i, ch in enumerate(s):
            g = self.glyphs[ord(ch) if ord(ch) < 256 else 63]
            cx = x + i * self.fw * scale
            if bg is not None:
                self.rect(cx, y, self.fw * scale, self.fh * scale, bg)
            for r in range(self.fh):
                bits = g[r]
                for b in range(8):
                    if bits & (0x80 >> b):
                        c = color if grad is None else grad(r / self.fh)
                        self.rect(cx + b * scale, y + r * scale, scale, scale, c)


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def heat(v):  # 0..1 -> dark blue, magenta, orange, yellow
    stops = [(0.0, (16, 18, 48)), (0.35, (120, 30, 140)), (0.7, (240, 110, 40)), (1.0, (255, 240, 120))]
    for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
        if v <= t1:
            return lerp(c0, c1, (v - t0) / (t1 - t0))
    return stops[-1][1]


def main():
    m = intmodel.IntModel(sys.argv[1])
    font = load_psf(sys.argv[2])
    n = int(sys.argv[4]) if len(sys.argv) > 4 else 38
    toks, pos, logits = [1], 0, None
    for pos in range(n):
        logits = m.forward(toks[-1], pos, keep=True)
        toks.append(int(np.argmax(logits)))
    # the display shows the state while computing token n: last logits, attention of position pos
    att = np.zeros((m.L, pos + 1))
    hs, kvmul = m.HS, m.NH // m.NKV
    for l in range(m.L):
        q = m.trace[f"L{l}.q"]
        for h in range(m.NH):
            kh = h // kvmul
            _, p = intmodel.attention_head(q[h * hs:(h + 1) * hs], m.kc[l, :pos + 1, kh * hs:(kh + 1) * hs],
                                           m.vc[l, :pos + 1, kh * hs:(kh + 1) * hs], m.isq, m.exp_t)
            att[l] += p / 65536.0 / m.NH
    lf = logits / 65536.0
    pr = np.exp(lf - lf.max())
    pr /= pr.sum()
    top = np.argsort(-pr)[:5]

    s = Screen(font)
    CY, MAG, AMB, WHITE, DIM = (90, 230, 255), (255, 80, 200), (255, 190, 70), (230, 235, 255), (110, 120, 160)
    # header
    s.rect(0, 0, W, 96, (14, 16, 40))
    s.rect(0, 94, W, 2, (60, 70, 140))
    s.text(32, 16, "LLAMA ON GPGPU", 4, None, grad=lambda t: lerp(CY, MAG, t))
    s.text(800, 22, "stories15M  int8  Q16", 2, WHITE)
    s.text(800, 56, "GPGPU @ 40 MHz", 2, DIM)
    # story panel (x 32..800, 48 x 18 cells of 16 x 32)
    s.rect(32, 112, 768, 592, (16, 18, 44))
    text = b"".join(m.pieces[t] if i else b"" for i, t in enumerate(toks[1:])).decode(errors="replace").lstrip()
    pieces = [m.pieces[t].decode(errors="replace") for t in toks[1:]]
    cols, rows, x0, y0 = 46, 18, 48, 120
    line, lines, owner = "", [], []
    cur_owner = []
    k = len(pieces) - 1
    for ti, p in enumerate(pieces):
        p = p.lstrip() if ti == 0 else p
        for ch in p:
            if ch == "\n" or len(line) >= cols:
                lines.append(line); owner.append(cur_owner)
                line, cur_owner = "", []
                if ch == "\n":
                    continue
                if ch == " ":
                    continue
            line += ch
            cur_owner.append(ti)
    lines.append(line); owner.append(cur_owner)
    # word wrap (re-flow on spaces)
    words, ow = [], []
    for ti, p in enumerate(pieces):
        p = p.lstrip() if ti == 0 else p
        for j, part in enumerate(p.split(" ")):
            if j > 0:
                words.append(" "); ow.append(ti)
            for ch in part:
                words.append(ch); ow.append(ti)
    out, oo, cur, co = [], [], "", []
    i = 0
    while i < len(words):
        # next word
        j = i
        while j < len(words) and words[j] != " ":
            j += 1
        w = "".join(words[i:j])
        if len(cur) + len(w) > cols:
            out.append(cur.rstrip()); oo.append(co); cur, co = "", []
        cur += w; co += ow[i:j]
        if j < len(words):
            cur += " "; co.append(ow[j])
        i = j + 1
    out.append(cur); oo.append(co)
    for r, (ln, own) in enumerate(zip(out[-rows:], oo[-rows:])):
        for c, ch in enumerate(ln):
            age = k - own[c] if c < len(own) else 99
            col = AMB if age == 0 else lerp(MAG, WHITE, min(age, 4) / 4) if age < 5 else WHITE
            bg = (90, 50, 20) if age == 0 else None
            s.text(x0 + c * 16, y0 + r * 32, ch, 2, col, bg=bg)
    last_r = min(len(out), rows) - 1
    s.rect(x0 + len(out[-1]) * 16 + 2, y0 + last_r * 32 + 4, 12, 26, CY)  # cursor
    # right panel
    px0 = 832
    s.rect(px0, 112, 416, 592, (16, 18, 44))
    s.text(px0 + 16, 120, "NEXT TOKEN", 2, CY)
    for i, t in enumerate(top):
        y = 160 + i * 34
        raw = m.pieces[t].decode(errors="replace")
        tokstr = {"\n": "<newline>", " ": "<space>"}.get(raw, raw.strip())[:9]
        s.text(px0 + 16, y, f"{tokstr:<9}", 2, WHITE if i else AMB)
        bw = int(200 * pr[t] / pr[top[0]])
        s.rect(px0 + 176, y + 6, 200, 20, (30, 34, 70))
        s.rect(px0 + 176, y + 6, bw, 20, lerp(MAG, CY, i / 4) if i else AMB)
        s.text(px0 + 382, y + 8, f"{int(round(100 * pr[t])):2d}%", 1, DIM)
    s.text(px0 + 16, 340, "ATTENTION", 2, CY)
    s.text(px0 + 176, 348, f"layer x position", 1, DIM)
    hx, hw = px0 + 48, 352
    for l in range(m.L):
        y = 380 + l * 22
        s.text(px0 + 16, y + 3, f"L{l}", 1, DIM)
        a = att[l] / att[l].max()
        for x in range(hw):
            t = min(int(x * (pos + 1) / hw), pos)
            s.rect(hx + x, y, 1, 18, heat(math.sqrt(a[t])))
    s.text(px0 + 16, 528, "3.71 tok/s", 2, AMB)
    s.text(px0 + 200, 536, "56 MB/s weights", 1, WHITE)
    s.text(px0 + 16, 572, f"pos {pos + 1:3d}/{m.S}   88 kernels/token", 1, WHITE)
    s.text(px0 + 16, 592, "gemv 91%  attention 6%  other 3%", 1, DIM)
    # sparkline of tok/s
    rng = np.random.default_rng(3)
    sp = 3.71 + 0.05 * rng.standard_normal(48)
    for i, v in enumerate(sp):
        hgt = int(20 + (v - 3.5) * 60)
        s.rect(px0 + 16 + i * 8, 680 - hgt, 6, hgt, lerp(CY, MAG, i / 47))
    Image.fromarray(s.px).save(sys.argv[3])
    print(sys.argv[3], "tokens:", n, "pos:", pos + 1)


if __name__ == "__main__":
    main()
