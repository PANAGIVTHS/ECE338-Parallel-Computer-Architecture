#!/usr/bin/env python3
"""Turn a bench_host UART log into a table and the paper's plots.

    analyze.py <uart.log> <out dir> [--label "GPU @ 90.91 MHz"]

Reads the RESULT and STALLS lines (software/programs/bench_host.h) of one or
more benchmark programs (their console output, concatenated) and writes
  results.csv   every measurement, with throughputs and speedups
  table.md      the same, for reading
  speedup.pdf/.png   speedup over the A9 scalar, largest size per benchmark
  stalls.pdf/.png    where the GPU's cycles go, largest size per benchmark
"""
import argparse
import csv
import re
import sys
from pathlib import Path

RESULT = ["bench", "size", "work", "gpu_ns", "gpu_cycles", "scalar_cold_ns", "scalar_ns",
          "neon_cold_ns", "neon_ns", "gpu_bad", "neon_bad"]
LEAVES = ["ST_RING_FULL", "ST_ADMIT", "ST_DATA", "LD_RING_FULL", "LD_ADMIT", "LD_DATA",
          "BRAM", "PIPE_FILL", "BRANCH", "LOAD_USE", "MUL", "ISSUED"]
# The stall leaves, grouped for the plot (in stacking order)
GROUPS = [
    ("Issued", ["ISSUED"]),
    ("DDR load", ["LD_RING_FULL", "LD_ADMIT", "LD_DATA"]),
    ("DDR store", ["ST_RING_FULL", "ST_ADMIT", "ST_DATA"]),
    ("Shared memory", ["BRAM"]),
    ("MUL latency", ["MUL"]),
    ("Other hazards", ["PIPE_FILL", "BRANCH", "LOAD_USE"]),
]
UNITS = {"vecadd": "elements", "gemm": "MACs", "nbody-bench": "interactions",
         "mandel-bench": "iterations", "conv2d": "pixels", "jacobi": "points"}
NAMES = {"vecadd": "vecadd", "gemm": "GEMM", "nbody-bench": "N-body", "mandel-bench": "Mandelbrot",
         "conv2d": "Sobel", "jacobi": "Jacobi"}
# Reference categorical palette (dataviz skill), validated light-mode slots
C_GPU, C_SCALAR, C_NEON = "#2a78d6", "#eb6834", "#1baf7a"
STALL_COLORS = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#e87ba4", "#008300"]
INK, MUTED, GRID = "#0b0b0b", "#52514e", "#e4e3df"


def parse(log):
    results, stalls, header = [], {}, {}
    for line in Path(log).read_text(errors="replace").splitlines():
        line = line.strip()
        if line.startswith("GPU:") or line.startswith("CPU,"):
            header[line.split(",")[0].split(":")[0]] = line
        if line.startswith("RESULT,"):
            v = line.split(",")[1:]
            r = dict(zip(RESULT, v))
            for k in RESULT[1:]:
                r[k] = int(r[k])
            results.append(r)
        elif line.startswith("STALLS,"):
            v = line.split(",")[1:]
            stalls[(v[0], int(v[1]))] = dict(zip(["kernel_cycles"] + LEAVES, map(int, v[2:])))
    return results, stalls, header


def derive(r):
    r = dict(r)
    for k in ("gpu", "scalar", "neon"):
        r[f"{k}_gops"] = r["work"] / r[f"{k}_ns"]  # units per ns = G units/s
    r["speedup_vs_scalar"] = r["scalar_ns"] / r["gpu_ns"]
    r["speedup_vs_neon"] = r["neon_ns"] / r["gpu_ns"]
    r["neon_vs_scalar"] = r["scalar_ns"] / r["neon_ns"]
    r["launch_ns"] = None
    return r


def largest(rows):
    best = {}
    for r in rows:
        if r["bench"] not in best or r["work"] > best[r["bench"]]["work"]:
            best[r["bench"]] = r
    return [best[b] for b in UNITS if b in best]


def write_tables(rows, stalls, out, label, header):
    with open(out / "results.csv", "w", newline="") as f:
        cols = RESULT + ["gpu_gops", "scalar_gops", "neon_gops", "speedup_vs_scalar",
                         "speedup_vs_neon", "neon_vs_scalar"] + LEAVES
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({**r, **stalls.get((r["bench"], r["size"]), {})})
    lines = [f"# {label}", "", *(f"- `{h}`" for h in header.values()), "",
             "Times are best-of-reps (warm caches for the A9). Throughput in G units/s "
             "(units per benchmark below). Speedup = A9 time / GPU time.", "",
             "| Benchmark | Size | Work | GPU ms | GPU cycles | A9 scalar ms | A9 NEON ms | "
             "GPU Gu/s | NEON Gu/s | GPU vs scalar | GPU vs NEON | NEON vs scalar | wrong words |",
             "|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        lines.append(
            f"| {NAMES[r['bench']]} | {r['size']} | {r['work']:,} {UNITS[r['bench']]} | "
            f"{r['gpu_ns'] / 1e6:.3f} | {r['gpu_cycles']:,} | {r['scalar_ns'] / 1e6:.3f} | "
            f"{r['neon_ns'] / 1e6:.3f} | {r['gpu_gops']:.4f} | {r['neon_gops']:.4f} | "
            f"{r['speedup_vs_scalar']:.2f}x | {r['speedup_vs_neon']:.2f}x | {r['neon_vs_scalar']:.2f}x | "
            f"{r['gpu_bad']} / {r['neon_bad']} |")
    lines += ["", "Cold-cache A9 runs (first run after a full clean+invalidate):", "",
              "| Benchmark | Size | scalar cold ms | NEON cold ms |", "|---|---|---|---|"]
    for r in rows:
        lines.append(f"| {NAMES[r['bench']]} | {r['size']} | {r['scalar_cold_ns'] / 1e6:.3f} | "
                     f"{r['neon_cold_ns'] / 1e6:.3f} |")
    lines += ["", "GPU cycle breakdown (warp 0, % of kernel cycles):", "",
              "| Benchmark | Size | " + " | ".join(g for g, _ in GROUPS) + " |",
              "|---|---|" + "---|" * len(GROUPS)]
    for r in rows:
        s = stalls.get((r["bench"], r["size"]))
        if not s:
            continue
        tot = sum(s[l] for l in LEAVES)
        lines.append(f"| {NAMES[r['bench']]} | {r['size']} | " +
                     " | ".join(f"{100 * sum(s[l] for l in ls) / tot:.1f}" for _, ls in GROUPS) + " |")
    (out / "table.md").write_text("\n".join(lines) + "\n")


def style(ax):
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color(MUTED)
    ax.tick_params(colors=MUTED, labelcolor=INK)
    ax.set_axisbelow(True)


def plot_speedup(rows, out, label):
    import matplotlib.pyplot as plt
    from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator
    big = largest(rows)
    names = [NAMES[r["bench"]] for r in big]
    series = [("A9 scalar -O2", [1.0] * len(big), C_SCALAR),
              ("A9 NEON -O3", [r["neon_vs_scalar"] for r in big], C_NEON),
              (label, [r["speedup_vs_scalar"] for r in big], C_GPU)]
    fig, ax = plt.subplots(figsize=(3.5, 2.4), dpi=200)
    width = 0.26
    for k, (name, vals, color) in enumerate(series):
        xs = [i + (k - 1) * (width + 0.02) for i in range(len(big))]
        ax.bar(xs, vals, width, color=color, label=name, edgecolor="white", linewidth=0.6)
        if k == 2:
            for x, v in zip(xs, vals):
                ax.text(x, v * 1.08, f"{v:.1f}x", ha="center", va="bottom", fontsize=5.5, color=INK)
    ax.set_yscale("log")
    lo = min(min(v) for _, v, _ in series)
    hi = max(max(v) for _, v, _ in series)
    ticks = [t for t in (0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50) if lo / 1.5 <= t <= hi * 1.5]
    ax.set_ylim(min(ticks + [lo]) / 1.3, max(ticks + [hi]) * 1.6)
    ax.yaxis.set_major_locator(FixedLocator(ticks))
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: f"{v:g}x"))
    ax.yaxis.set_minor_locator(NullLocator())
    ax.axhline(1.0, color=MUTED, linewidth=0.6)
    ax.set_xticks(range(len(big)))
    ax.set_xticklabels(names, fontsize=6, rotation=20, ha="right")
    ax.set_ylabel("Speedup over A9 scalar (log)", fontsize=6.5, color=INK)
    ax.tick_params(axis="y", labelsize=6)
    ax.grid(axis="y", color=GRID, linewidth=0.5)
    style(ax)
    ax.legend(fontsize=5.5, frameon=False, ncol=3, loc="upper center", bbox_to_anchor=(0.5, 1.16))
    fig.tight_layout()
    for ext in ("pdf", "png"):
        fig.savefig(out / f"speedup.{ext}", bbox_inches="tight")
    plt.close(fig)


def plot_stalls(rows, stalls, out):
    import matplotlib.pyplot as plt
    big = [r for r in largest(rows) if (r["bench"], r["size"]) in stalls]
    fig, ax = plt.subplots(figsize=(3.5, 2.2), dpi=200)
    ys = list(range(len(big)))[::-1]
    left = [0.0] * len(big)
    for (gname, leaves), color in zip(GROUPS, STALL_COLORS):
        vals = []
        for r in big:
            s = stalls[(r["bench"], r["size"])]
            vals.append(100 * sum(s[l] for l in leaves) / sum(s[l] for l in LEAVES))
        ax.barh(ys, vals, left=left, color=color, label=gname, height=0.62,
                edgecolor="white", linewidth=0.8)
        left = [a + b for a, b in zip(left, vals)]
    ax.set_yticks(ys)
    ax.set_yticklabels([NAMES[r["bench"]] for r in big], fontsize=6.5)
    ax.set_xlim(0, 100)
    ax.set_xlabel("Share of GPU kernel cycles (%)", fontsize=6.5, color=INK)
    ax.tick_params(axis="x", labelsize=6)
    style(ax)
    ax.legend(fontsize=5.5, frameon=False, ncol=3, loc="upper center", bbox_to_anchor=(0.5, 1.25))
    fig.tight_layout()
    for ext in ("pdf", "png"):
        fig.savefig(out / f"stalls.{ext}", bbox_inches="tight")
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("out")
    ap.add_argument("--label", default="GPU (32 lanes)")
    a = ap.parse_args()
    results, stalls, header = parse(a.log)
    if not results:
        sys.exit("no RESULT lines")
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    rows = [derive(r) for r in results]
    write_tables(rows, stalls, out, a.label, header)
    plot_speedup(rows, out, a.label)
    plot_stalls(rows, stalls, out)
    print((out / "table.md").read_text())


if __name__ == "__main__":
    main()
