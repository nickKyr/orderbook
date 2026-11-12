#!/usr/bin/env python3
"""Plot the lookup-policy benchmark (src/benchmark_lookup.cpp).

Input: either the CSV written by `./benchmark_lookup --csv results.csv`, or the plain
text that `./benchmark_lookup` prints (use --from-log), e.g.

    ./build/benchmark_lookup > bench.txt
    python3 docs/plot_lookup.py --from-log bench.txt docs/
    ./build/benchmark_lookup --csv docs/lookup.csv
    python3 docs/plot_lookup.py docs/lookup.csv docs/

Writes, in light and dark variants:
    lookup_add_cancel_vs_book_size[_dark].png  mean latency vs book size, add and cancel
    lookup_tail_spread[_dark].png              min / median / p99 per policy and book size

On a coarse clock (Apple Silicon: 24 MHz = 41.67 ns per tick) single-op
medians are mostly 0 or 1 tick. The mean over many quantized samples is
still an unbiased estimate, so the first figure plots the mean (or the
batched mean when the CSV has it) and shades everything below one tick.
Requires matplotlib.
"""
import argparse
import csv
import re
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FixedLocator, FuncFormatter, NullFormatter, NullLocator

THEMES = {
    "light": dict(surface="#fcfcfb", text="#0b0b0b", text2="#52514e", grid="#e1e0d9", band="#efeee9",
                  c=["#2a78d6", "#eb6834", "#1baf7a"]),
    "dark": dict(surface="#1a1a19", text="#f0efec", text2="#c3c2b7", grid="#2c2c2a", band="#262624",
                 c=["#3987e5", "#d95926", "#199e70"]),
}
# Fixed entity -> slot / line style / marker, so colours never depend on which policies are present.
ORDER = ["unordered_map", "linked list", "direct array", "flat hash"]
STYLE = {"unordered_map": (0, "-", "o"), "linked list": (1, (0, (5, 3)), "s"), "direct array": (2, "-", "D")}


def short_policy(p):
    p = p.split(" (")[0].strip()
    return {"std::unordered_map": "unordered_map"}.get(p, p)


def load(path, from_log):
    rows = []
    if from_log:
        pat = re.compile(r"^(add|cancel|match)\s+(.+?)\s+(\d+)\s+min=\s*([\d.]+)\s+median=\s*([\d.]+)"
                         r"\s+p99=\s*([\d.]+)\s+mean=\s*([\d.]+)")
        for line in open(path):
            m = pat.match(line)
            if m:
                op, pol, n, mn, md, p99, mean = m.groups()
                rows.append(dict(op=op, policy=short_policy(pol), book_n=int(n), min=float(mn),
                                 median=float(md), p99=float(p99), mean=float(mean)))
    else:
        for r in csv.DictReader(open(path)):
            r = {k: (v if k in ("op", "policy") else float(v)) for k, v in r.items() if v != ""}
            r["policy"] = short_policy(r["policy"])
            rows.append(r)
    data = defaultdict(lambda: defaultdict(list))
    for r in rows:
        data[r["op"]][r["policy"]].append(r)
    for d in data.values():
        for v in d.values():
            v.sort(key=lambda r: r["book_n"])
    return data


def detect_tick(data):
    """Smallest positive spacing among reported values = timer resolution, if quantized."""
    vals = sorted({round(r[k], 1) for d in data.values() for v in d.values() for r in v
                   for k in ("min", "median", "p99")})
    pos = [v for v in vals if v > 0]
    if not pos:
        return None
    t = pos[0]
    small = [v for v in pos if v < 12 * pos[0]]   # fit on the first few ticks, where k is unambiguous
    for _ in range(5):   # refine: printed values are rounded to whole ns (41/42, 83/84 for a 41.67 ns tick)
        ks = [max(1, round(v / t)) for v in small]
        t = sum(v * k for v, k in zip(small, ks)) / sum(k * k for k in ks)
    check = [v for v in pos if v < 60 * t]
    on_grid = sum(1 for v in check if abs(v - round(v / t) * t) <= 1.5) / len(check)
    return t if on_grid > 0.9 and t > 5 else None


def ns_fmt(v, _=None):
    return f"{v/1000:.3g} µs" if v >= 1000 else f"{v:.3g} ns"


def count_fmt(v, _=None):
    return f"{v/1000:g}K" if v >= 1000 else f"{v:g}"


def style_axes(ax, t):
    ax.set_facecolor(t["surface"])
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(t["grid"])
    ax.tick_params(colors=t["text2"], labelsize=9, length=0, pad=6)
    ax.grid(True, color=t["grid"], linewidth=1)
    ax.set_axisbelow(True)
    ax.xaxis.label.set_color(t["text2"])


def log_axes(ax, lo, hi):
    ax.set_yscale("log")
    ax.set_ylim(lo, hi)
    ticks = [m * 10**e for e in range(-1, 7) for m in (1, 2, 5) if lo <= m * 10**e <= hi]
    ax.yaxis.set_major_locator(FixedLocator(ticks))
    ax.yaxis.set_major_formatter(FuncFormatter(ns_fmt))
    ax.yaxis.set_minor_locator(NullLocator())
    ax.yaxis.set_minor_formatter(NullFormatter())


def header(fig, t, title, sub):
    fig.patch.set_facecolor(t["surface"])
    fig.text(0.012, 0.975, title, fontsize=13, fontweight="bold", color=t["text"], va="top")
    fig.text(0.012, 0.912, sub, fontsize=9.5, color=t["text2"], va="top")


def policies(data):
    present = {p for d in data.values() for p in d}
    return [p for p in ORDER if p in present and p in STYLE]


def fig_mean(data, t, out, suffix, tick):
    pols = policies(data)
    fig, axes = plt.subplots(1, 2, figsize=(9.4, 4.5), dpi=150)
    key = "batch_mean" if any("batch_mean" in r for v in data["add"].values() for r in v) else "mean"
    allv = [max(r[key], 1) for op in ("add", "cancel") for p in pols for r in data[op][p]]
    lo, hi = max(min(allv) / 2, 1), max(allv) * 2.5
    for ax, op in zip(axes, ("add", "cancel")):
        style_axes(ax, t)
        if tick:
            ax.axhspan(lo, tick, color=t["band"], zorder=0, linewidth=0)
            ax.axhline(tick, color=t["text2"], linewidth=1, linestyle=(0, (2, 2)), zorder=1)
        for p in pols:
            rs = data[op][p]
            slot, ls, mk = STYLE[p]
            xs, ys = [r["book_n"] for r in rs], [max(r[key], lo * 1.05) for r in rs]
            ax.plot(xs, ys, color=t["c"][slot], linewidth=2, linestyle=ls, marker=mk, markersize=7,
                    markeredgecolor=t["surface"], markeredgewidth=2, label=p, zorder=3)
            ax.annotate(ns_fmt(round(rs[-1][key])), (xs[-1], ys[-1]), xytext=(7, 0), textcoords="offset points",
                        fontsize=8.5, color=t["text"], fontweight="bold", va="center")
        ax.set_xscale("log")
        ax.xaxis.set_major_formatter(FuncFormatter(count_fmt))
        ax.xaxis.set_minor_locator(NullLocator())
        ax.set_xlim(right=max(r["book_n"] for p in pols for r in data[op][p]) * 3)
        log_axes(ax, lo, hi)
        ax.set_xlabel("resting orders in the book")
        ax.set_title(f"{op}_order(), {'batched ' if key == 'batch_mean' else ''}mean per op",
                     fontsize=10, color=t["text"], loc="left", pad=8)
    axes[0].legend(loc="upper left", frameon=False, fontsize=9, labelcolor=t["text"], handlelength=2.6)
    sub = "Linked list grows ~linearly with book size (O(n)); hash map and direct array stay flat (O(1))."
    if tick:
        what = "batched mean (valid below one tick)" if key == "batch_mean" else "mean of quantized samples"
        sub += f"\nShaded: below one {tick:.1f} ns clock tick. Single-op medians are tick counts, so the {what} is plotted."
    header(fig, t, "Lookup policy cost vs book size", sub)
    fig.subplots_adjust(left=0.085, right=0.98, top=0.76 if tick else 0.8, bottom=0.13, wspace=0.22)
    fig.savefig(out / f"lookup_add_cancel_vs_book_size{suffix}.png", facecolor=fig.get_facecolor())
    plt.close(fig)


def fig_spread(data, t, out, suffix, tick):
    """Dot = median, whisker = min..p99, per policy (offset) at each book size."""
    pols = policies(data)
    fig, axes = plt.subplots(1, 2, figsize=(9.4, 4.5), dpi=150)
    pos = [r[k] for op in ("add", "cancel") for p in pols for r in data[op][p] for k in ("min", "p99") if r[k] > 0]
    lo = (tick / 3) if tick else max(min(pos) / 2, 1)   # zeros (sub-tick readings) sit on this floor
    hi = max(pos) * 2
    for ax, op in zip(axes, ("add", "cancel")):
        style_axes(ax, t)
        ns = sorted({r["book_n"] for p in pols for r in data[op][p]})
        if tick:
            ax.axhspan(lo, tick, color=t["band"], zorder=0, linewidth=0)
        for k, p in enumerate(pols):
            slot, _, mk = STYLE[p]
            for r in data[op][p]:
                x = ns.index(r["book_n"]) + (k - (len(pols) - 1) / 2) * 0.22
                y0, y1, ym = max(r["min"], lo), max(r["p99"], lo), max(r["median"], lo)
                ax.vlines(x, y0, y1, color=t["c"][slot], linewidth=2, zorder=2)
                ax.plot(x, ym, marker=mk, markersize=7, color=t["c"][slot], markeredgecolor=t["surface"],
                        markeredgewidth=2, zorder=3, label=p if r is data[op][p][0] else None, linestyle="none")
        ax.set_xticks(range(len(ns)), [count_fmt(n) for n in ns])
        ax.grid(False, axis="x")
        log_axes(ax, lo, hi)
        ax.set_xlabel("resting orders in the book")
        ax.set_title(f"{op}_order(): median, whisker min..p99", fontsize=10, color=t["text"], loc="left", pad=8)
        if tick:
            ax.text(-0.45, lo * 1.12, "0 = read as zero ticks", fontsize=8, color=t["text2"], ha="left", va="bottom")
    axes[0].legend(loc="upper left", frameon=False, fontsize=9, labelcolor=t["text"])
    sub = "A long whisker means unpredictable latency: the p99 is what a strategy feels on a bad tick."
    if tick:
        sub += f"\nShaded: below one {tick:.1f} ns clock tick, where single-op values are not resolvable."
    header(fig, t, "Latency spread per operation", sub)
    fig.subplots_adjust(left=0.085, right=0.98, top=0.76 if tick else 0.8, bottom=0.13, wspace=0.22)
    fig.savefig(out / f"lookup_tail_spread{suffix}.png", facecolor=fig.get_facecolor())
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("outdir", nargs="?", default=".")
    ap.add_argument("--from-log", action="store_true", help="input is ./benchmark_lookup text output")
    a = ap.parse_args()
    data = load(a.input, a.from_log)
    tick = detect_tick(data)
    out = Path(a.outdir)
    out.mkdir(parents=True, exist_ok=True)
    plt.rcParams["font.family"] = "DejaVu Sans"
    for theme, t in THEMES.items():
        sfx = "" if theme == "light" else "_dark"
        fig_mean(data, t, out, sfx, tick)
        fig_spread(data, t, out, sfx, tick)
    print(f"timer tick detected: {tick:.2f} ns" if tick else "no timer quantization detected")
    print("wrote figures to", out)


if __name__ == "__main__":
    main()
