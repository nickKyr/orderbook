#!/usr/bin/env python3
"""Plot the top-of-book read cost before/after a change (benchmark_best_price.cpp).

    python3 docs/plot_best_price.py docs/best_price.csv docs/

The CSV holds one row per (variant, band width): variant,band_levels,median_ns,min_ns.
Writes best_price_vs_band.png and best_price_vs_band_dark.png. Requires matplotlib.
"""
import csv
import sys
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator

THEMES = {
    "light": dict(surface="#fcfcfb", text="#0b0b0b", text2="#52514e", grid="#e1e0d9",
                  before="#eb6834", after="#2a78d6"),
    "dark": dict(surface="#1a1a19", text="#f0efec", text2="#c3c2b7", grid="#2c2c2a",
                 before="#d95926", after="#3987e5"),
}
# Fixed style per variant; unknown variants get the "after" style.
STYLE = {"before": ("before", (0, (5, 3)), "s"), "after": ("after", "-", "o")}


def ns_fmt(v, _=None):
    return f"{v / 1000:.3g} µs" if v >= 1000 else f"{v:.3g} ns"


def levels_fmt(v, _=None):
    v = int(v)
    return f"{v >> 20}M" if v >= 1 << 20 else f"{v >> 10}K" if v >= 1024 else str(v)


def main():
    src = Path(sys.argv[1] if len(sys.argv) > 1 else "docs/best_price.csv")
    out = Path(sys.argv[2] if len(sys.argv) > 2 else src.parent)
    data = defaultdict(list)
    for r in csv.DictReader(open(src)):
        data[r["variant"]].append((int(r["band_levels"]), float(r["median_ns"])))
    for v in data.values():
        v.sort()
    plt.rcParams["font.family"] = "DejaVu Sans"

    for theme, t in THEMES.items():
        fig, ax = plt.subplots(figsize=(8.6, 4.4), dpi=150)
        fig.patch.set_facecolor(t["surface"])
        ax.set_facecolor(t["surface"])
        for s in ("top", "right"):
            ax.spines[s].set_visible(False)
        for s in ("left", "bottom"):
            ax.spines[s].set_color(t["grid"])
        ax.tick_params(colors=t["text2"], labelsize=9, length=0, pad=6)
        ax.grid(True, color=t["grid"], linewidth=1)
        ax.set_axisbelow(True)

        for variant, pts in data.items():
            role, ls, mk = STYLE.get(variant, STYLE["after"])
            xs, ys = [p[0] for p in pts], [p[1] for p in pts]
            ax.plot(xs, ys, color=t[role], linewidth=2, linestyle=ls, marker=mk, markersize=7,
                    markeredgecolor=t["surface"], markeredgewidth=2, label=variant, zorder=3)
            ax.annotate(f"{variant}: {ns_fmt(ys[-1])}", (xs[-1], ys[-1]), xytext=(8, 0),
                        textcoords="offset points", va="center", fontsize=9,
                        color=t["text"], fontweight="bold")

        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        ax.xaxis.set_major_locator(FixedLocator(sorted({p[0] for v in data.values() for p in v})))
        ax.xaxis.set_major_formatter(FuncFormatter(levels_fmt))
        ax.xaxis.set_minor_locator(NullLocator())
        allx = [p[0] for v in data.values() for p in v]
        ally = [p[1] for v in data.values() for p in v]
        ax.set_xlim(min(allx) / 1.3, max(allx) * 5)
        lo, hi = min(ally) / 2, max(ally) * 2
        ax.set_ylim(lo, hi)
        ax.yaxis.set_major_locator(FixedLocator(
            [m * 10 ** e for e in range(-1, 7) for m in (1, 10) if lo <= m * 10 ** e <= hi]))
        ax.yaxis.set_major_formatter(FuncFormatter(ns_fmt))
        ax.yaxis.set_minor_locator(NullLocator())
        ax.set_xlabel("price levels in the band (best prices in the middle)", color=t["text2"])
        ax.legend(loc="upper left", frameon=False, fontsize=9, labelcolor=t["text"], handlelength=2.6)

        fig.text(0.012, 0.975, "Top-of-book read vs price-band width", fontsize=13,
                 fontweight="bold", color=t["text"], va="top")
        fig.text(0.012, 0.915, "make_top_of_book(): best bid/ask and their sizes; median of 15 runs of "
                 "1,000,000 calls.\nBefore: bitset scan from the band's edge. After: cached best-level index.",
                 fontsize=9, color=t["text2"], va="top", linespacing=1.4)
        fig.subplots_adjust(left=0.1, right=0.97, top=0.78, bottom=0.13)
        suffix = "" if theme == "light" else "_dark"
        fig.savefig(out / f"best_price_vs_band{suffix}.png", facecolor=fig.get_facecolor())
        plt.close(fig)
    print("wrote", out / "best_price_vs_band.png", "and _dark")


if __name__ == "__main__":
    main()
