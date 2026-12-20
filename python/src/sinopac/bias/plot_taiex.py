"""
plot_taiex.py
=============

Draws the one market figure of the report: the TAIEX close over the backtest
period, with the first day, the peak and the last day labelled and the buffer
month of the period split shaded.

    research/python -m sinopac.bias.plot_taiex

Reads data/market.sqlite (market_indices, market_sqlite_meta) and
config/market.yaml (memory_probe_periods); writes
research/report/figures/taiex_backtest.png. matplotlib is installed in
research/.venv, not in the main .venv. Chinese labels use the Noto Sans TC
files bundled with the report.
"""
from __future__ import annotations
from sinopac.plotting import use_cjk_font
from sinopac.paths import REPO_ROOT, REPORT_RESULTS

import sqlite3
from datetime import date
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.dates as mdates  # noqa: E402
import matplotlib.pyplot as plt  # noqa: E402
import yaml  # noqa: E402
from matplotlib import font_manager  # noqa: E402

ROOT = REPO_ROOT
MARKET_DB = ROOT / "data" / "market.sqlite"
MARKET_YAML = ROOT / "config" / "market.yaml"
OUT = REPORT_RESULTS / "taiex_backtest.png"

SERIES = "#1b4ca7"      # the report's accent colour (research/report/theme.typ)
INK = "#1f2933"         # labels and values
MUTED = "#6b7785"       # axis text
GRID = "#e3e8ee"        # grid lines and the shaded band
SCALE = 10000           # prices are stored as integers scaled by 10000


def to_date(yyyymmdd: int) -> date:
    return date(yyyymmdd // 10000, yyyymmdd // 100 % 100, yyyymmdd % 100)


def load() -> tuple[list[date], list[float]]:
    conn = sqlite3.connect(f"file:{MARKET_DB}?mode=ro", uri=True)
    try:
        start = dict(conn.execute("SELECT key, value FROM market_sqlite_meta"))["start"].replace("-", "")
        rows = conn.execute(
            "SELECT trade_date, close FROM market_indices WHERE index_code = 'TWSE:TAIEX' "
            "AND trade_date >= ? AND close IS NOT NULL ORDER BY trade_date", (int(start),)).fetchall()
    finally:
        conn.close()
    return [to_date(d) for d, _ in rows], [c / SCALE for _, c in rows]


def main() -> None:
    use_cjk_font()
    plt.rcParams["axes.unicode_minus"] = False

    days, closes = load()
    periods = yaml.safe_load(MARKET_YAML.read_text(encoding="utf-8"))["memory_probe_periods"]
    buffer_start, buffer_end = periods["buffer"]["start"], periods["buffer"]["end"]

    fig, ax = plt.subplots(figsize=(7.2, 3.1), dpi=220)
    ax.axvspan(buffer_start, buffer_end, color=GRID, lw=0, zorder=0)
    ax.plot(days, closes, color=SERIES, lw=2, solid_capstyle="round", zorder=3)

    peak = max(range(len(closes)), key=closes.__getitem__)
    # Label offsets in points, chosen so no label sits on the line or on the axis:
    # the first day above-right of its marker, the peak above, the last day below
    # the November low.
    points = [(0, "left", (2, 22)), (peak, "center", (0, 8)), (len(days) - 1, "right", (2, -26))]
    for i, align, offset in points:
        ax.scatter([days[i]], [closes[i]], s=36, color=SERIES, edgecolor="white", linewidth=2, zorder=4)
        ax.annotate(f"{days[i]:%Y-%m-%d}\n{closes[i]:,.0f}", (days[i], closes[i]), xytext=offset,
                    textcoords="offset points", ha=align, va="bottom" if offset[1] > 0 else "top",
                    fontsize=8, color=INK, linespacing=1.25)

    top = max(closes) * 1.12
    ax.set_ylim(min(closes) * 0.92, top)
    ax.text(buffer_start, top * 0.995, "前期", ha="right", va="top", fontsize=8, color=MUTED)
    ax.text(buffer_end, top * 0.995, "後期", ha="left", va="top", fontsize=8, color=MUTED)

    ax.xaxis.set_major_locator(mdates.MonthLocator(interval=2))
    ax.xaxis.set_major_formatter(mdates.DateFormatter("%Y-%m"))
    ax.yaxis.set_major_formatter(lambda v, _pos: f"{v:,.0f}")
    ax.tick_params(colors=MUTED, labelsize=8, length=0)
    ax.grid(axis="y", color=GRID, lw=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.spines["bottom"].set_color(GRID)
    ax.margins(x=0.02)

    fig.tight_layout(pad=0.6)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(OUT, facecolor="white")
    print(f"wrote {OUT} ({len(days)} trading days, {days[0]} to {days[-1]}; peak {closes[peak]:,.2f} on {days[peak]})")


if __name__ == "__main__":
    main()
