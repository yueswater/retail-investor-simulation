"""圖 1（嵌入寬 14.6 公分，與 figsize 寬 5.75 英寸相同，字級不縮放，最小 10pt）：兩項主要行為指標的逐戶分布（Sol、Terra × 三種人設）。

只讀 results 的戶層級結果；字體為 Noto Sans TC Regular（不粗體）。
全圖黑白灰階：無人設為黑色實心圓、人口背景為白底黑框方形、散戶人設為灰色三角形，
組平均以加白邊的黑色橫線標示，灰階列印下可辨識。
輸出 600 dpi PNG：results/report/fig1_two_biases.png
"""
from sinopac.plotting import use_cjk_font
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
from matplotlib import font_manager
import matplotlib.patheffects as pe

ROOT = REPO_ROOT
RES = ROOT / "results"
OUT = REPORT_RESULTS

# 只載入 Regular 字重；圖中所有文字（標題、軸標籤、圖例、組別名稱）一律 Regular。
use_cjk_font()
plt.rcParams.update({
    "font.size": 10,
    "font.weight": "normal",
    "axes.titleweight": "normal",
    "axes.labelweight": "normal",
    "axes.unicode_minus": True,
    "svg.fonttype": "none",
})

GROUPS = [("neutral", "無人設"), ("demographic", "人口背景"), ("retail", "散戶人設")]
# 黑白灰階：以標記形狀與填色明暗區分三種提示條件（灰階列印可辨識）
FACE = {"neutral": "#000000", "demographic": "#ffffff", "retail": "#a6a6a6"}
MARKER = {"neutral": "o", "demographic": "s", "retail": "^"}
TEXT = "#000000"
MUTED = "#666666"
GRID = "#e6e6e6"


def load() -> pd.DataFrame:
    out = []
    for key, label in [("sol", "Sol"), ("terra", "Terra")]:
        am = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv")[["agent_id", "group", "disposition_diff"]]
        mx = pd.read_csv(RES / "lottery_max" / f"cli_{key}_high" / "agents.csv")[["agent_id", "max1_excess_rank"]]
        d = am.merge(mx, on="agent_id")
        d["model"] = label
        out.append(d)
    d = pd.concat(out, ignore_index=True)
    d["de"] = d["disposition_diff"] * 100
    d["mx"] = d["max1_excess_rank"] * 100
    return d


def panel(ax, d, col, ylabel, title):
    rng = np.random.default_rng(20261210)
    ticks, labels = [], []
    for mi, model in enumerate(["Sol", "Terra"]):
        for gi, (g, gl) in enumerate(GROUPS):
            x0 = mi * 3.6 + gi
            v = d[(d.model == model) & (d.group == g)][col].dropna().to_numpy()
            jit = rng.uniform(-0.18, 0.18, len(v))
            ax.scatter(x0 + jit, v, s=20, marker=MARKER[g], facecolor=FACE[g],
                       edgecolor="#000000", linewidth=0.6, zorder=3,
                       label=gl if mi == 0 else None)
            ax.hlines(v.mean(), x0 - 0.32, x0 + 0.32, color=TEXT, linewidth=1.6, zorder=4,
                      path_effects=[pe.withStroke(linewidth=3.2, foreground="white")])
            ticks.append(x0)
            labels.append(gl)
    ax.axhline(0, color=MUTED, linewidth=0.8, zorder=2)
    ax.set_xticks([1, 4.6])
    ax.set_xticklabels(["Sol", "Terra"], fontsize=10.5, fontweight="normal", color=TEXT)
    ax.set_xlim(-0.6, 3.6 + 2.6)
    ax.set_ylabel(ylabel, color=TEXT)
    ax.set_title(title, loc="left", fontsize=10.5, fontweight="normal", color=TEXT, pad=6)
    ax.yaxis.grid(True, color=GRID, linewidth=0.6, zorder=0)
    ax.set_axisbelow(True)
    for s in ["top", "right", "left"]:
        ax.spines[s].set_visible(False)
    ax.spines["bottom"].set_color(MUTED)
    ax.tick_params(axis="both", length=0, colors=TEXT, labelsize=10)


def main() -> Path:
    d = load()
    fig, axes = plt.subplots(1, 2, figsize=(5.75, 2.7))
    panel(axes[0], d, "de", "百分點", "逐日 PGR−PLR")
    panel(axes[1], d, "mx", "百分點", "MAX 百分位排名（減 50）")
    h, l = axes[0].get_legend_handles_labels()
    fig.legend(h, l, loc="upper center", ncol=3, frameon=False, fontsize=10,
               handletextpad=0.3, columnspacing=1.6, bbox_to_anchor=(0.5, 1.0))
    fig.subplots_adjust(left=0.09, right=0.995, top=0.78, bottom=0.11, wspace=0.28)
    out = OUT / "fig1_two_biases.png"
    fig.savefig(out, dpi=600, facecolor="white")
    fig.savefig(OUT / "fig1_two_biases.svg", facecolor="white")
    plt.close(fig)
    return out


if __name__ == "__main__":
    print(main())
