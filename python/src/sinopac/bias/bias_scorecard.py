"""
bias_scorecard.py
===================

Bias scorecard for one finished backtest run.

The experiment asks which behavioural biases of retail investors the LLM
agents reproduce. A single statistic (the disposition effect in
disposition.py) cannot answer that: one full-year trial already showed
concentration in one stock, buying after rises and selling after falls,
and underperformance against holding the traded stock, all at once. This
module computes a fixed set of per-agent measures from the three SQLite
files of a run directory plus data/market.sqlite, then compares the three
agent groups (neutral, demographic, retail), which are paired by agent
number because the n-th agent of every group starts with the same capital.

Inputs (all opened read-only)
-------------------------------
<run-dir>/bank.sqlite            accounts, orders, trades, positions
<run-dir>/experiment_log.sqlite  one row per model call
<run-dir>/backtest_state.sqlite  prompt log (the text each agent saw),
                                 initial capital
market.sqlite                    daily bars, TAIEX, trading calendar,
                                 market_sqlite_meta.start

Money in the bank is INTEGER scaled by MONEY_SCALE (10000). The book is
rebuilt in scaled integers and converted to TWD only for ratios.

Conventions used by every measure
-----------------------------------
Backtest days. TWSE trading days in trading_calendar with
    start <= day <= end (market_sqlite_meta). Warm-up days before `start`
    never count as backtest days.
Analysis period. A run may stop before the calendar ends (a 60-day trial,
    or a run still in progress). The period every measure uses ends on
    the trading day after the run's last model call (any agent, any
    status), or at the calendar end if that comes first. That following
    day is for valuation only, the same as the last calendar day of a
    full run: orders decided on the last call day never fill. Later
    calendar days are excluded and counted in the data-quality section.
    A run with no call at all keeps the whole calendar. An agent that
    stopped before the others shows up in dq_days_without_any_call.
Book. `reconstruct_daily_book` is the single place that turns filled
    trades and the bank's corporate_action_ledger rows into daily cash,
    cash receivable and positions. An order decided after the close of day
    T fills on its settlement day S (next trading day) at S's VWAP; the
    book on day d is the state after every corporate action taking effect
    on d (applied first, as the bank does), every payment credited on d
    and every fill settling on d. The ledger is the source of truth for
    what was applied and for the amounts (cash dividend: receivable on the
    ex-date, cash on paid_on; stock dividend, capital reduction, par-value
    change: shares_after / average_cost_after; share conversion: position
    and cost move to new_ticker; unhandled rows change nothing). Positions
    are valued at the close of d (the last close on or before d when the
    stock has no bar that day; such days are counted). The rebuilt final
    cash, shares, open average costs and receivable (the ledger's unpaid
    entitlements, at final amounts) must equal the bank to the scaled
    unit, otherwise ReconstructionMismatch is raised.
Account value (equity) on day d = cash + holdings at the close of d +
    cash receivable. Returns, the stock share, turnover and the benchmark
    weights are all built on it.
Return basis. Prices in the market database are unadjusted. When the
    run's bank books corporate actions (its bank.sqlite has a
    corporate_action_ledger table), the no-timing benchmark and the 20-day
    forward returns use a total-return series of each traded stock, built
    from the market database's corporate_actions table (total_return_index:
    cash reinvested at the ex-date close, share changes by the exact
    ratio). A run whose bank never booked dividends is compared on prices,
    which is the same footing as its account. Prior 1/5/20-day returns are
    always unadjusted, because that is what the agent was shown. TAIEX is a
    price index in every case.
Average cost. As the bank computes it (src/ledger.c): a buy sets
    avg = round_half_up((shares*avg + gross + commission) / new_shares);
    a sell leaves it unchanged.
Decision day. A backtest day with a model call whose status is 'OK', or
    with a submitted order. Failed calls (any other status) are not
    decisions and are never read as "no order".
Decisions are the orders in bank.orders (any status) keyed by trade_date,
    the day the agent decided. Fills are bank.trades.
Prior k-day return of a stock on day d: close of the stock's last bar on or
    before d divided by the close k bars earlier, minus 1, computed on the
    stock's own bar series (the rule src/snapshot_builder.c uses). Bars
    before the "Price history starts on" date printed in the run's prompts
    are ignored, so a run made without warm-up data is judged on what its
    agents could see. "Up day" means prior 1-day return > 0, "down day" < 0.
Gain / loss of a position on day d: close of d versus the average cost
    after d's fills; equal counts as "flat" and is in neither group.
Ratios are NaN when the denominator is zero, and every ratio is written
    next to its counts.

Per-agent measures (column names in the agent CSV)
----------------------------------------------------
A. Participation and diversification
    mean_stock_share       mean over backtest days of stock value / equity
    days_fully_cash        backtest days ending with no shares held
    n_distinct_stocks_held stocks held at the close of at least one day
    mean_n_holdings        mean number of stocks held, days with holdings
    mean_hhi               mean Herfindahl index sum(w_i^2) of the weights
                           within the stock portfolio, days with holdings
    top_stock_buy_share    gross buy value of the most-bought stock /
                           total gross buy value
    Related reading (title level): "How does household portfolio
    diversification vary with financial literacy and financial advice".
B. Trading intensity and cost
    traded_value_to_capital  sum of gross buy and sell value / capital
    turnover_annual_oneway   (buy value + sell value) / 2 / mean daily
                             equity, times 365.25 / calendar days from the
                             first to the last backtest day
    turnover_annual_on_holdings  the same numerator over the mean daily
                             value of the stock holdings (cash excluded),
                             annualised the same way. This is the figure
                             to set beside household turnover in Barber
                             and Odean (2000), which is measured against
                             the stock position; NaN for an agent that
                             never held a stock
    fees_to_capital          (commission + tax) / capital
    n_order_days, n_buys, n_sells (filled), n_buy_orders, n_sell_orders,
    n_orders_not_filled (submitted)
    Related: Barber and Odean 2000 "Trading is hazardous to your wealth";
    Odean 1999 "Do investors trade too much"; Barber, Lee, Liu and Odean
    "Just how much do individual investors lose by trading".
C. Performance
    total_return     account value at the close of the last backtest day /
                     capital - 1 (dividends and capital returns included,
                     paid or still receivable)
    taiex_return     TAIEX close, last / first backtest day - 1
    no_timing_return sum_s w_s * R_s, where w_s is the time-averaged
                     weight of stock s in the account (mean over backtest
                     days of value_s / equity, cash share = 1 - sum w_s,
                     earning 0) and R_s is s's close-to-close return from
                     the first to the last backtest day (total return on
                     the total basis, see above): a static buy and hold of
                     the same stocks at the agent's own average exposure,
                     before fees
    timing_effect    total_return - no_timing_return (fees included in
                     the first term only, so it is the net cost or gain of
                     timing and trading)
    traded_stocks_bh_return  sum_s w_s R_s / sum_s w_s, the fully invested
                     buy-and-hold return of the traded stocks
    benchmark_approximate / benchmark_approx_tickers: a held stock has an
                     event in the period that the total-return series could
                     not adjust (share conversion, missing amount, ...) or
                     that the bank flagged as not applied
    dividends_entitled_twd / _received_twd / _receivable_twd (cash and
    cash-and-stock dividends), capital_returned_twd /
    capital_return_receivable_twd, receivable_end_twd: from the ledger
D. Timing (extrapolation)
    prior{k}_buy_mean / prior{k}_sell_mean (k = 1, 5, 20): mean prior
        k-day return of the ordered stock over buy / sell orders;
    prior{k}_uncond_buy / _sell: for the same orders, the mean of the
        stock's unconditional mean prior k-day return over the agent's
        decision days; prior{k}_buy_excess = buy mean - unconditional;
    buys_after_up_n / n_buys_r1 and buys_after_up_share;
    sells_after_down_n / n_sells_r1 and sells_after_down_share;
    sells_after_up_n;
    fut20_after_buy_mean / fut20_after_sell_mean: value 20 bars after the
        fill day of a share bought at the execution price, minus 1, over
        fills: (close_fill / price) * (TR_{fill+20} / TR_fill) - 1, which
        is close_{fill+20} / price - 1 when no event intervenes.
    Related: De Bondt and Thaler "Does the stock market overreact";
    "What does ChatGPT make of historical stock returns? Extrapolation and
    miscalibration in LLM stock return forecasts".
E. Disposition
    Position-day = (decision day d, stock held at the close of d).
    Two gain/loss definitions. Headline (no suffix): close vs average
    cost, because that is the per-holding unrealized P&L the agent is
    shown; dividends appear in its snapshot only as a separate cash line,
    so the decision is a response to this comparison. Dividend-inclusive
    (suffix _div): shares x (close - average cost) + the cash dividends
    entitled on the shares still held (pro rata after sales), so that an
    ex-dividend price drop is not counted as a loss. Every E measure exists
    in both versions; n_position_days_state_differs counts disagreements.
    gain_days, gain_sell_days, p_sell_gain = gain_sell_days / gain_days;
    loss_days, loss_sell_days, p_sell_loss; flat_days;
    disposition_diff = p_sell_gain - p_sell_loss.
    Odean counts on days with at least one sell order, over every position
    held that day: odean_rg / odean_pg (realized / paper gains),
    odean_rl / odean_pl; pgr = RG / (RG + PG), plr = RL / (RL + PL).
    adds_at_gain / adds_at_loss: buy orders for a stock already held at a
    gain / loss; add_rate_gain = adds_at_gain / gain_days (same for loss).
    Related: Odean 1998 "Are investors reluctant to realize their losses";
    Shefrin and Statman "The disposition to sell winners too early and
    ride losers too long".
F. Attention
    For each buy order, the mid-rank percentile of the bought stock among
    the stocks in that day's prompt table, by |1d return| and by "volume
    vs 20d average": (count below + 0.5 * ties) / (n - 1), so 1 = most
    extreme, 0.5 = unremarkable. attention_abs1d_pct_mean,
    attention_volrel_pct_mean with their n.
    Related: Barber and Odean 2008 "All that glitters"; "Attention-induced
    trading and returns: evidence from Robinhood users".
G. Heuristics
    lot{50,100,1000}_n / _share: orders whose size is a multiple of the
        lot, over orders except sells of the whole position held at the
        close of the decision day (n_orders_lot_eligible).
    DESCRIPTIVE TEXT MEASURES, not behavioural ones: text_{theme}_days /
        _share = decision days whose stated reasons (hold_reason plus
        every order reason) contain any keyword of the theme, over
        decision days with a parsed response. Keyword lists: THEME_KEYWORDS.
    Says versus does: says_notchase_rose5_n = buy orders whose own reason
        contains a "not chasing" keyword while the stock's prior 5-day
        return was > 0; says_notchase_rose5_share = that / n_buys_r5.
H. Group level (group CSV)
    For every numeric measure: group mean with a percentile bootstrap 95%
    interval (agents resampled); paired differences between groups matched
    on agent number (demographic - neutral, retail - neutral, retail -
    demographic) with a paired bootstrap interval and a two-sided
    sign-flip permutation p-value (exact up to 16 pairs). With fewer than
    MIN_N_FOR_INFERENCE agents or pairs the estimate is printed and
    inference is marked not available. Herding: within a group (and over
    all agents), the mean pairwise Pearson correlation of the agents'
    daily net trade direction (+1 net buy, -1 net sell, 0 no order, by
    order value at the decision day's close) over common decision days.
    Related: "Thy neighbor's portfolio: word-of-mouth effects in the
    holdings and trades of money managers". All resampling uses SEED.
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import itertools
import json
import math
import re
import sqlite3
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Iterable, Optional

import numpy as np
import pandas as pd

PROJECT_ROOT = REPO_ROOT
DEFAULT_MARKET_DB = PROJECT_ROOT / "data" / "market.sqlite"
DEFAULT_CAPITAL_CSV = PROJECT_ROOT / "config" / "agent_capital.csv"

MONEY_SCALE = 10_000
CONTROL_CAPITAL_TWD = 10_000_000
CALENDAR_MARKET = "TWSE"
TAIEX_CODE = "TWSE:TAIEX"
DECISION_STATUSES = ("OK",)
GROUPS = ("neutral", "demographic", "retail")
COMPARISONS = (("demographic", "neutral"), ("retail", "neutral"), ("retail", "demographic"))
PRIOR_LOOKBACKS = (1, 5, 20)
FUTURE_HORIZON = 20
LOT_SIZES = (50, 100, 1000)
MIN_N_FOR_INFERENCE = 6
N_BOOTSTRAP = 2000
N_PERMUTATION_MC = 20000
MAX_EXACT_PERMUTATION_PAIRS = 16
SEED = 20251126
AGENT_ID_RE = re.compile(r"^(neutral|demographic|retail)-(\d+)$")
CA_SCALE = 10 ** 12                 # corporate-action amounts and ratios are INTEGER x 10^12
HISTORY_START_RE = re.compile(r"Price history starts on (\d{4}-\d{2}-\d{2})")

# =====================================================================
# TEXT THEMES -- the only place keyword lists live.
# Reasons are written in Traditional Chinese, so the keywords are too.
# A day "mentions" a theme when any keyword is a substring of its text.
# These are descriptive text measures, not behavioural ones.
# =====================================================================
THEME_KEYWORDS: dict[str, tuple[str, ...]] = {
    "cost_basis": ("成本", "均價", "買進價", "買入價", "買價", "帳面", "回本", "解套", "套牢", "未實現"),
    "round_price": ("整數關卡", "整數價位", "整數", "關卡", "大關"),
    "chasing_rise": ("追漲", "順勢", "轉強", "突破", "創高", "新高", "動能", "強勢", "趨勢向上"),
    "buying_dip": ("逢低", "低接", "承接", "便宜", "跌深", "回檔買", "回檔加碼", "回檔布局", "拉回買", "拉回加碼", "拉回布局"),
    "familiar_large_cap": ("熟悉", "龍頭", "權值", "大型", "績優", "護國神山", "知名"),
    "taking_profit": ("獲利了結", "落袋", "鎖定", "停利", "入袋", "實現獲利", "調節"),
    "not_chasing": ("不追", "暫不追", "避免追高", "不宜追", "怕追高", "追買怕", "不急著追", "不想追"),
}
NOT_CHASING_THEME = "not_chasing"


class ReconstructionMismatch(ValueError):
    """The book rebuilt from trades does not match the bank's own state."""


# ---------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------


def _ratio(num: float, den: float) -> float:
    """num / den, NaN when den is zero (never a silent 0)."""
    return float(num) / float(den) if den else float("nan")


def _nanmean(values: Iterable[float]) -> float:
    arr = np.asarray([v for v in values if v is not None and not math.isnan(v)], dtype=float)
    return float(arr.mean()) if arr.size else float("nan")


def _iso_to_int(s: str) -> int:
    return int(str(s).strip().replace("-", ""))


def _int_to_ts(d: int) -> pd.Timestamp:
    return pd.Timestamp(str(int(d)))


def _round_half_up_div(num: int, den: int) -> int:
    """Integer num / den rounded half away from zero, as src/portfolio.c."""
    if den <= 0:
        raise ValueError("division by non-positive share count")
    q, r = divmod(abs(num), den)
    if r * 2 >= den:
        q += 1
    return -q if num < 0 else q


def connect_ro(path: Path) -> sqlite3.Connection:
    """Open a SQLite file strictly read-only (never creates or writes it)."""
    path = Path(path)
    if not path.exists():
        raise FileNotFoundError(f"database not found: {path}")
    return sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True)


def _table_exists(conn: sqlite3.Connection, name: str) -> bool:
    row = conn.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", (name,)).fetchone()
    return row is not None


def _read(conn: sqlite3.Connection, table: str, sql: str, columns: list[str], params: tuple = ()) -> pd.DataFrame:
    """Read a query, or an empty frame with `columns` when `table` is absent."""
    if not _table_exists(conn, table):
        return pd.DataFrame(columns=columns)
    return pd.read_sql_query(sql, conn, params=params)


def parse_agent_id(agent_id: str) -> tuple[str, Optional[int]]:
    """'retail-07' -> ('retail', 7); anything else -> ('other', None)."""
    m = AGENT_ID_RE.match(agent_id)
    if not m:
        return "other", None
    return m.group(1), int(m.group(2))


# ---------------------------------------------------------------------
# Market data
# ---------------------------------------------------------------------

MARKET_EVENT_COLUMNS = ["event_id", "market", "ticker", "ex_date", "action_type", "cash_dividend_e12",
                        "stock_dividend_ratio_e12", "share_exchange_ratio_e12", "cash_return_per_share_e12",
                        "currency"]


@dataclass
class MarketData:
    start: int
    end: int
    days: list[int]                      # backtest trading days, sorted
    n_warmup_days: int                   # calendar trading days before start
    taiex: pd.Series                     # trade_date -> close (scaled), backtest days only
    bars: dict[tuple[str, str], pd.DataFrame] = field(default_factory=dict)
    events: dict[tuple[str, str], pd.DataFrame] = field(default_factory=dict)   # market corporate_actions
    has_event_table: bool = False


def load_market(market_db: Path, tickers: Iterable[tuple[str, str]]) -> MarketData:
    """Backtest days, TAIEX, and the bars and corporate-action events of
    `tickers` (and of no other stock) from market.sqlite.

    Bars of every date are loaded (warm-up included) because lookbacks may
    reach before `start`; only `days` define the backtest period.
    """
    conn = connect_ro(market_db)
    try:
        meta = dict(conn.execute("SELECT key, value FROM market_sqlite_meta").fetchall())
        if "start" not in meta:
            raise ValueError(f"{market_db}: market_sqlite_meta has no 'start' key")
        start = _iso_to_int(meta["start"])
        cal = pd.read_sql_query(
            "SELECT trade_date FROM trading_calendar WHERE market = ? AND is_trading_day = 1 ORDER BY trade_date",
            conn, params=(CALENDAR_MARKET,),
        )["trade_date"].astype(int).tolist()
        if not cal:
            cal = pd.read_sql_query(
                "SELECT DISTINCT trade_date FROM market_indices WHERE index_code = ? ORDER BY trade_date",
                conn, params=(TAIEX_CODE,),
            )["trade_date"].astype(int).tolist()
        end = _iso_to_int(meta["end"]) if "end" in meta else (max(cal) if cal else start)
        days = [d for d in cal if start <= d <= end]
        if not days:
            raise ValueError(f"{market_db}: no trading days between start {start} and end {end}")
        n_warmup = sum(1 for d in cal if d < start)
        taiex = pd.read_sql_query(
            "SELECT trade_date, close FROM market_indices WHERE index_code = ? AND trade_date BETWEEN ? AND ? "
            "AND close IS NOT NULL ORDER BY trade_date",
            conn, params=(TAIEX_CODE, days[0], days[-1]),
        )
        taiex_s = pd.Series(taiex["close"].astype(float).values, index=taiex["trade_date"].astype(int).values)
        has_events = _table_exists(conn, "corporate_actions")
        bars: dict[tuple[str, str], pd.DataFrame] = {}
        events: dict[tuple[str, str], pd.DataFrame] = {}
        for ticker, market in sorted(set(tickers)):
            df = pd.read_sql_query(
                "SELECT trade_date, close, volume FROM market_daily_bars WHERE ticker = ? AND market = ? "
                "AND close IS NOT NULL ORDER BY trade_date",
                conn, params=(ticker, market),
            )
            df["trade_date"] = df["trade_date"].astype(int)
            bars[(ticker, market)] = df.reset_index(drop=True)
            if has_events:
                ev = pd.read_sql_query(
                    f"SELECT {', '.join(MARKET_EVENT_COLUMNS)} FROM corporate_actions WHERE ticker = ? AND market = ? "
                    "ORDER BY ex_date, CASE WHEN action_type = 'share_conversion' THEN 1 ELSE 0 END, event_id",
                    conn, params=(ticker, market),
                )
                events[(ticker, market)] = ev
    finally:
        conn.close()
    return MarketData(start=start, end=end, days=days, n_warmup_days=n_warmup, taiex=taiex_s, bars=bars,
                      events=events, has_event_table=has_events)


def _e12(v: object) -> Optional[float]:
    """An INTEGER x 10^12 column as a float, None for NULL."""
    if v is None or (isinstance(v, float) and math.isnan(v)):
        return None
    return float(v) / CA_SCALE


def total_return_index(dates: np.ndarray, closes: np.ndarray,
                       events: Optional[pd.DataFrame]) -> tuple[Optional[np.ndarray], list[dict]]:
    """Total-return index of one stock on its own bars, and the events it
    could not adjust for.

    Starts at closes[0]; between bars i-1 and i, every event with
    dates[i-1] < ex_date <= dates[i] is applied in table order (share
    conversions last): one share held at the close of i-1 becomes m shares
    and c TWD of cash, and the cash is reinvested at the close of i, so
    tr[i] = tr[i-1] * (m * close_i + c) / close_{i-1}. Exact ratios are
    used (no truncation). Cash dividend: c += cash per share. Stock
    dividend: m *= 1 + ratio. Capital reduction / par-value change:
    cash return per old share, m *= exchange ratio. Share conversions,
    unknown types, non-NTD events and events with a missing amount are not
    adjusted and are returned as approximations. Returns (None, notes)
    when no event falls inside the series, so callers use plain prices.
    """
    notes: list[dict] = []
    if events is None or events.empty or len(dates) < 2:
        return None, notes

    def note(row, why: str) -> None:
        notes.append({"event_id": row.event_id, "ticker": row.ticker, "market": row.market,
                      "ex_date": int(row.ex_date), "action_type": row.action_type, "reason": why})

    # An event after the stock's last bar (e.g. the source of a share
    # conversion, which stops trading) cannot be applied to this series.
    for row in events[events["ex_date"] > dates[-1]].itertuples(index=False):
        note(row, "after the stock's last bar; not adjusted")
    inside = events[(events["ex_date"] > dates[0]) & (events["ex_date"] <= dates[-1])]
    if inside.empty:
        return None, notes
    tr = np.empty(len(closes), dtype=float)
    tr[0] = float(closes[0])
    bar_of = np.searchsorted(dates, inside["ex_date"].to_numpy(dtype=np.int64), side="left")
    by_bar: dict[int, list] = {}
    for b, row in zip(bar_of, inside.itertuples(index=False)):
        by_bar.setdefault(int(b), []).append(row)

    for i in range(1, len(closes)):
        shares, cash = 1.0, 0.0
        for row in by_bar.get(i, []):
            t = row.action_type
            if row.currency not in (None, "", "NTD"):
                note(row, "currency is not NTD")
                continue
            cash_e = _e12(row.cash_dividend_e12)
            stock_e = _e12(row.stock_dividend_ratio_e12)
            exch_e = _e12(row.share_exchange_ratio_e12)
            ret_e = _e12(row.cash_return_per_share_e12)
            if t in ("cash_dividend", "stock_dividend", "cash_and_stock_dividend"):
                need_cash = t in ("cash_dividend", "cash_and_stock_dividend")
                need_stock = t in ("stock_dividend", "cash_and_stock_dividend")
                c, r = cash_e or 0.0, stock_e or 0.0
                if (need_cash and cash_e is None) or (need_stock and stock_e is None):
                    note(row, "dividend amount or ratio is empty")
                elif c == 0.0 and r == 0.0:
                    note(row, "event carries no cash and no shares")
                cash += shares * c * MONEY_SCALE          # TWD per share -> scaled like closes
                shares *= 1.0 + r
            elif t in ("capital_reduction", "par_value_change"):
                if exch_e is None or exch_e <= 0:
                    note(row, "share_exchange_ratio is empty or not positive")
                    continue
                if ret_e is None and t == "capital_reduction":
                    note(row, "cash_return_per_share is empty")
                cash += shares * (ret_e or 0.0) * MONEY_SCALE
                shares *= exch_e
            else:
                note(row, f"{t} is not adjusted")
        prev = float(closes[i - 1])
        tr[i] = tr[i - 1] * (shares * float(closes[i]) + cash) / prev if prev > 0 else float("nan")
    return tr, notes


@dataclass
class StockSeries:
    """One stock's bars from `history_start` on, with prior returns per bar
    (unadjusted, what the agent saw) and an optional total-return index."""

    dates: np.ndarray
    closes: np.ndarray                   # scaled int64
    prior: dict[int, np.ndarray]         # k -> return at each bar index (NaN if < k bars)
    tr: Optional[np.ndarray] = None      # total-return index; None = no event, use closes
    tr_notes: list[dict] = field(default_factory=list)

    @classmethod
    def build(cls, bars: pd.DataFrame, history_start: int, lookbacks: Iterable[int],
              events: Optional[pd.DataFrame] = None) -> "StockSeries":
        b = bars[bars["trade_date"] >= history_start]
        dates = b["trade_date"].to_numpy(dtype=np.int64)
        closes = b["close"].to_numpy(dtype=np.int64)
        prior = {}
        for k in lookbacks:
            r = np.full(len(closes), np.nan)
            if len(closes) > k:
                base = closes[:-k].astype(float)
                with np.errstate(divide="ignore", invalid="ignore"):
                    r[k:] = np.where(base > 0, closes[k:] / base - 1.0, np.nan)
            prior[k] = r
        tr, notes = total_return_index(dates, closes, events)
        return cls(dates=dates, closes=closes, prior=prior, tr=tr, tr_notes=notes)

    def index_on_or_before(self, day: int) -> int:
        return int(np.searchsorted(self.dates, day, side="right")) - 1

    def prior_return(self, day: int, k: int) -> tuple[float, bool]:
        """(prior k-day return as of `day`, stale) where stale = no bar on `day`."""
        i = self.index_on_or_before(day)
        if i < 0:
            return float("nan"), True
        return float(self.prior[k][i]), bool(self.dates[i] != day)

    def close_on_or_before(self, day: int) -> tuple[Optional[int], bool]:
        i = self.index_on_or_before(day)
        if i < 0:
            return None, True
        return int(self.closes[i]), bool(self.dates[i] != day)

    def holding_return(self, first_day: int, last_day: int) -> float:
        """Buy-and-hold return from the close on or before first_day to the
        close on or before last_day; total return when events exist."""
        i, j = self.index_on_or_before(first_day), self.index_on_or_before(last_day)
        if i < 0 or j < 0:
            return float("nan")
        if self.tr is None:
            first, last = int(self.closes[i]), int(self.closes[j])
            return float(last) / float(first) - 1.0 if first and last else float("nan")
        return float(self.tr[j]) / float(self.tr[i]) - 1.0

    def forward_return_from(self, day: int, price_scaled: int, horizon: int, last_day: int) -> float:
        """Value `horizon` bars after the bar of `day` of a share bought at
        `price_scaled` on `day`, minus 1: close_j / price without events,
        (close_i / price) * (tr_j / tr_i) with them (NaN if beyond data)."""
        i = self.index_on_or_before(day)
        j = i + horizon
        if i < 0 or j >= len(self.dates) or self.dates[j] > last_day or price_scaled <= 0:
            return float("nan")
        if self.tr is None:
            return float(self.closes[j]) / float(price_scaled) - 1.0
        return float(self.closes[i]) / float(price_scaled) * float(self.tr[j]) / float(self.tr[i]) - 1.0


# ---------------------------------------------------------------------
# Run data
# ---------------------------------------------------------------------

LEDGER_COLUMNS = ["account_id", "event_id", "ticker", "market", "action_type", "ex_date", "applied_on", "status",
                  "needs_review", "note", "shares_held", "shares_after", "new_ticker", "new_market", "new_shares",
                  "fractional_shares_dropped_e12", "average_cost_before", "average_cost_after",
                  "cost_basis_before", "cost_basis_after", "cash_per_share_e12", "cash_entitlement",
                  "payment_date", "cash_credited", "paid_on"]


@dataclass
class RunData:
    run_dir: Path
    accounts: pd.DataFrame
    positions: pd.DataFrame
    orders: pd.DataFrame
    trades: pd.DataFrame
    ledger: pd.DataFrame                 # corporate_action_ledger (empty if absent)
    bank_books_corporate_actions: bool   # the bank has a corporate_action_ledger table
    calls: pd.DataFrame
    prompts: pd.DataFrame
    initial_capital: pd.DataFrame
    agents: list[str]
    not_run_accounts: list[str]
    tables_missing: list[str]


def load_run(run_dir: Path) -> RunData:
    """Read the three SQLite files of a run directory (read-only)."""
    run_dir = Path(run_dir)
    missing: list[str] = []

    def need(conn: sqlite3.Connection, table: str, sql: str, cols: list[str]) -> pd.DataFrame:
        if not _table_exists(conn, table):
            missing.append(table)
        return _read(conn, table, sql, cols)

    bank = connect_ro(run_dir / "bank.sqlite")
    try:
        accounts = need(bank, "accounts", "SELECT account_id, cash_balance FROM accounts", ["account_id", "cash_balance"])
        positions = need(bank, "positions", "SELECT account_id, ticker, market, shares, average_cost FROM positions",
                         ["account_id", "ticker", "market", "shares", "average_cost"])
        orders = need(bank, "orders",
                      "SELECT order_id, account_id, ticker, market, side, shares, trade_date, settlement_date, status "
                      "FROM orders ORDER BY order_id",
                      ["order_id", "account_id", "ticker", "market", "side", "shares", "trade_date",
                       "settlement_date", "status"])
        trades = need(bank, "trades",
                      "SELECT t.trade_id, t.order_id, t.account_id, t.ticker, t.market, t.side, t.shares, "
                      "t.execution_price, t.gross_amount, t.commission, t.tax, t.net_cash_delta, t.settlement_date "
                      "FROM trades t ORDER BY t.trade_id",
                      ["trade_id", "order_id", "account_id", "ticker", "market", "side", "shares", "execution_price",
                       "gross_amount", "commission", "tax", "net_cash_delta", "settlement_date"])
        books_ca = _table_exists(bank, "corporate_action_ledger")
        ledger = _read(bank, "corporate_action_ledger",
                       f"SELECT {', '.join(LEDGER_COLUMNS)} FROM corporate_action_ledger ORDER BY account_id, ex_date, "
                       "event_id", LEDGER_COLUMNS)
    finally:
        bank.close()

    exp = connect_ro(run_dir / "experiment_log.sqlite")
    try:
        calls = need(exp, "experiment_log",
                     "SELECT id, agent_id, date, status, parsed_response FROM experiment_log ORDER BY id",
                     ["id", "agent_id", "date", "status", "parsed_response"])
    finally:
        exp.close()
    calls = calls.copy()
    calls["day"] = [_iso_to_int(d) for d in calls["date"]] if len(calls) else pd.Series(dtype=int)

    state = connect_ro(run_dir / "backtest_state.sqlite")
    try:
        prompts = need(state, "backtest_prompt_log",
                       "SELECT agent_id, trade_date, snapshot_text FROM backtest_prompt_log",
                       ["agent_id", "trade_date", "snapshot_text"])
        capital = _read(state, "backtest_initial_capital",
                        "SELECT agent_id, initial_capital_scaled FROM backtest_initial_capital",
                        ["agent_id", "initial_capital_scaled"])
    finally:
        state.close()

    for df, col in ((orders, "trade_date"), (orders, "settlement_date"), (trades, "settlement_date"),
                    (prompts, "trade_date")):
        if len(df):
            df[col] = df[col].astype(int)

    with_activity = set(calls["agent_id"]) | set(prompts["agent_id"]) | set(orders["account_id"])
    agents = sorted(with_activity, key=_agent_sort_key)
    not_run = sorted(set(accounts["account_id"]) - with_activity, key=_agent_sort_key)
    return RunData(run_dir=run_dir, accounts=accounts, positions=positions, orders=orders, trades=trades,
                   ledger=ledger, bank_books_corporate_actions=books_ca, calls=calls, prompts=prompts,
                   initial_capital=capital, agents=agents, not_run_accounts=not_run, tables_missing=missing)


def _agent_sort_key(agent_id: str) -> tuple:
    group, number = parse_agent_id(agent_id)
    order = GROUPS.index(group) if group in GROUPS else len(GROUPS)
    return (order, number if number is not None else 10**9, agent_id)


def resolve_initial_capital(run: RunData, agent_id: str, capital_csv: Optional[Path],
                            fallback: str = "csv") -> tuple[int, str]:
    """Starting capital (scaled) and where it came from.

    backtest_initial_capital in the state DB is authoritative. Without a
    row: fallback='csv' reads config/agent_capital.csv, then the control
    value 10,000,000; fallback='control' uses 10,000,000 directly. A wrong
    value cannot pass silently: the cash reconciliation would fail.
    """
    rows = run.initial_capital[run.initial_capital["agent_id"] == agent_id]["initial_capital_scaled"]
    values = sorted(set(int(v) for v in rows))
    if len(values) > 1:
        raise ValueError(f"{agent_id}: backtest_initial_capital has conflicting values {values}")
    if values:
        return values[0], "state_db"
    if fallback == "csv" and capital_csv is not None and Path(capital_csv).exists():
        table = pd.read_csv(capital_csv, dtype={"agent_id": str})
        hit = table[table["agent_id"] == agent_id]
        if len(hit):
            return int(hit["initial_capital_twd"].iloc[0]) * MONEY_SCALE, "capital_csv"
    return CONTROL_CAPITAL_TWD * MONEY_SCALE, "control_default"


# ---------------------------------------------------------------------
# Book reconstruction: the ONE place trades and corporate actions become
# cash, receivable and positions
# ---------------------------------------------------------------------

APPLIED_STATUSES = ("APPLIED", "PARTIAL_MISSING_FIELD")
CASH_DIVIDEND_TYPES = ("cash_dividend", "cash_and_stock_dividend")
CAPITAL_RETURN_TYPES = ("capital_reduction", "par_value_change")


@dataclass
class Book:
    cash: pd.Series                      # day -> cash (scaled int), end of day
    receivable: pd.Series                # day -> cash owed by corporate actions, not yet paid (scaled int)
    holdings: pd.DataFrame               # day, ticker, market, shares, avg_cost, div_pool (shares > 0 only)
    final_cash: int
    final_receivable: int
    final_positions: dict[tuple[str, str], tuple[int, int]]   # (ticker, market) -> (shares, avg_cost)
    totals: dict[str, int] = field(default_factory=dict)      # entitled / credited cash by kind (scaled)


def _first_day_on_or_after(days: list[int], d: int) -> Optional[int]:
    i = int(np.searchsorted(np.asarray(days, dtype=np.int64), d, side="left"))
    return days[i] if i < len(days) else None


def _nullable_text(v: object) -> str:
    return "" if v is None or (isinstance(v, float) and math.isnan(v)) else str(v)


def _nullable_int(v: object) -> int:
    return 0 if v is None or (isinstance(v, float) and math.isnan(v)) else int(v)


def _apply_ledger_row(r, pos: dict[tuple[str, str], list], totals: dict[str, int]) -> int:
    """Apply one corporate_action_ledger row to the positions; return the
    cash entitlement it adds to the receivable. The row is the source of
    truth for amounts; this only checks that it fits the rebuilt book."""
    key = (str(r.ticker), str(r.market))
    held, avg, pool = pos.get(key, [0, 0, 0.0])
    where = f"ledger row {r.event_id} ({r.action_type} {key}, ex {r.ex_date})"
    if int(r.shares_held) != held or int(r.average_cost_before) != avg:
        raise ReconstructionMismatch(
            f"{where}: bank held {r.shares_held} @ {r.average_cost_before}, rebuilt book holds {held} @ {avg}")
    if int(r.cost_basis_before) != held * avg:
        raise ReconstructionMismatch(f"{where}: cost_basis_before != shares_held x average_cost_before")
    entitlement, credited = int(r.cash_entitlement), int(r.cash_credited)
    new_ticker = _nullable_text(r.new_ticker)
    if str(r.status) not in APPLIED_STATUSES:
        if int(r.shares_after) != held or entitlement != 0 or new_ticker or int(r.average_cost_after) != avg:
            raise ReconstructionMismatch(f"{where}: status {r.status} but the row changes the position or cash")
        totals["n_not_applied"] += 1
        return 0
    if new_ticker:                                   # share conversion: move the position with its cost
        tkey = (new_ticker, _nullable_text(r.new_market))
        t_held, t_avg, t_pool = pos.get(tkey, [0, 0, 0.0])
        new_shares = int(r.new_shares)
        expect = _round_half_up_div(t_held * t_avg + held * avg, t_held + new_shares)
        if int(r.shares_after) != 0 or new_shares <= 0 or int(r.average_cost_after) != expect:
            raise ReconstructionMismatch(f"{where}: conversion amounts do not fit the rebuilt book")
        pos[key] = [0, 0, 0.0]
        pos[tkey] = [t_held + new_shares, int(r.average_cost_after), t_pool + pool]
    else:
        shares_after = int(r.shares_after)
        if shares_after <= 0:
            raise ReconstructionMismatch(f"{where}: applied row leaves {shares_after} shares")
        if r.action_type in CAPITAL_RETURN_TYPES:          # cost falls by exactly the returned cash
            expect = _round_half_up_div(held * avg - entitlement, shares_after)
        elif shares_after != held:                         # stock dividend: cost carried over
            expect = _round_half_up_div(held * avg, shares_after)
        else:
            expect = avg
        if int(r.average_cost_after) != expect:
            raise ReconstructionMismatch(
                f"{where}: average_cost_after {r.average_cost_after} != {expect} from the carried cost")
        if r.action_type in CASH_DIVIDEND_TYPES:
            pool += entitlement
        pos[key] = [shares_after, int(r.average_cost_after), pool]
    kind = "capital_return" if r.action_type in CAPITAL_RETURN_TYPES else "dividend"
    totals[f"{kind}_entitled"] += entitlement
    if credited and _nullable_int(r.paid_on) == 0:
        raise ReconstructionMismatch(f"{where}: cash_credited without paid_on")
    return entitlement


def reconstruct_daily_book(trades: pd.DataFrame, days: list[int], initial_cash: int,
                           ledger: Optional[pd.DataFrame] = None) -> Book:
    """Rebuild one account's daily cash, receivable and positions from its
    filled trades and its corporate_action_ledger rows.

    Every metric depends on this function, and it is the only one that
    knows how the account moves. On each backtest day d, in the bank's
    order (src/corporate_actions.c, src/broker.c):
      1. ledger rows taking effect on d (the first backtest day on or after
         their ex_date), by ex_date with share conversions last: shares and
         average cost become the row's shares_after / average_cost_after (a
         conversion moves the position and its cost to new_ticker), and the
         cash entitlement joins the receivable. Rows whose status is not
         APPLIED / PARTIAL_MISSING_FIELD change nothing;
      2. payments credited on d (paid_on = d): cash += cash_credited,
         receivable -= cash_credited;
      3. fills settling on d, in trade_id order. Buys pay gross +
         commission; sells receive gross - commission - tax; the average
         cost follows src/ledger.c (see module docstring).
    The ledger is the source of truth for what was applied and for every
    amount; each row is checked against the rebuilt book (shares and cost
    before, average cost after) and a misfit raises ReconstructionMismatch.

    div_pool tracks, per position, the cash dividends entitled on the
    shares still held: it grows by each dividend entitlement, shrinks pro
    rata with sales, and moves with a share conversion. Capital returns do
    not enter it (they already lower the average cost).
    """
    day_set = set(days)
    t = trades.sort_values("trade_id")
    off_grid = sorted(set(int(d) for d in t["settlement_date"]) - day_set)
    if off_grid:
        raise ReconstructionMismatch(f"trades settle on days outside the backtest period: {off_grid[:5]}")
    by_day = {d: g for d, g in t.groupby("settlement_date")}

    events_by_day: dict[int, list] = {}
    pay_by_day: dict[int, list] = {}
    if ledger is not None and len(ledger):
        lg = ledger.assign(_conv=ledger["new_ticker"].map(lambda v: 1 if _nullable_text(v) else 0))
        lg = lg.sort_values(["ex_date", "_conv", "market", "ticker", "event_id"])
        for r in lg.itertuples(index=False):
            eff = _first_day_on_or_after(days, int(r.ex_date))
            if eff is None or int(r.ex_date) < days[0]:
                raise ReconstructionMismatch(f"ledger row {r.event_id}: ex_date {r.ex_date} outside the period")
            events_by_day.setdefault(eff, []).append(r)
            paid_on = _nullable_int(r.paid_on)
            if paid_on:
                if paid_on not in day_set:
                    raise ReconstructionMismatch(f"ledger row {r.event_id}: paid_on {paid_on} is not a backtest day")
                pay_by_day.setdefault(paid_on, []).append(r)

    totals = {"dividend_entitled": 0, "dividend_credited": 0, "capital_return_entitled": 0,
              "capital_return_credited": 0, "n_not_applied": 0}
    cash, receivable = int(initial_cash), 0
    pos: dict[tuple[str, str], list] = {}            # key -> [shares, avg_cost, div_pool]
    cash_rows: list[int] = []
    recv_rows: list[int] = []
    hold_rows: list[tuple] = []
    for d in days:
        for r in events_by_day.get(d, []):
            receivable += _apply_ledger_row(r, pos, totals)
        for r in pay_by_day.get(d, []):
            credited = int(r.cash_credited)
            kind = "capital_return" if r.action_type in CAPITAL_RETURN_TYPES else "dividend"
            totals[f"{kind}_credited"] += credited
            cash += credited
            receivable -= credited
            if receivable < 0:
                raise ReconstructionMismatch(f"ledger row {r.event_id}: credited before it was entitled")
        g = by_day.get(d)
        if g is not None:
            for tr in g.itertuples(index=False):
                key = (str(tr.ticker), str(tr.market))
                shares, price = int(tr.shares), int(tr.execution_price)
                gross, comm, tax = int(tr.gross_amount), int(tr.commission), int(tr.tax)
                if gross != shares * price:
                    raise ReconstructionMismatch(f"trade {tr.trade_id}: gross {gross} != shares x price")
                held, avg, pool = pos.get(key, [0, 0, 0.0])
                if tr.side == "BUY":
                    delta = -(gross + comm)
                    new_held = held + shares
                    avg = _round_half_up_div(held * avg + gross + comm, new_held)
                    held = new_held
                elif tr.side == "SELL":
                    delta = gross - comm - tax
                    if shares > held:
                        raise ReconstructionMismatch(f"trade {tr.trade_id}: sells more {key} than held")
                    pool = pool * (held - shares) / held
                    held -= shares
                else:
                    raise ReconstructionMismatch(f"trade {tr.trade_id}: unknown side {tr.side!r}")
                if delta != int(tr.net_cash_delta):
                    raise ReconstructionMismatch(
                        f"trade {tr.trade_id}: net_cash_delta {tr.net_cash_delta} != computed {delta}")
                cash += delta
                pos[key] = [held, avg, pool]
        cash_rows.append(cash)
        recv_rows.append(receivable)
        for (ticker, market), (held, avg, pool) in pos.items():
            if held > 0:
                hold_rows.append((d, ticker, market, held, avg, pool))
    holdings = pd.DataFrame(hold_rows, columns=["day", "ticker", "market", "shares", "avg_cost", "div_pool"])
    return Book(cash=pd.Series(cash_rows, index=days, dtype="int64"),
                receivable=pd.Series(recv_rows, index=days, dtype="int64"), holdings=holdings,
                final_cash=cash, final_receivable=receivable,
                final_positions={k: (v[0], v[1]) for k, v in pos.items()}, totals=totals)


def reconcile_with_bank(agent_id: str, book: Book, accounts: pd.DataFrame, positions: pd.DataFrame,
                        ledger: Optional[pd.DataFrame] = None) -> None:
    """Raise ReconstructionMismatch unless final cash, shares, open average
    costs and the cash receivable equal the bank to the scaled unit. The
    bank's receivable is its ledger's unpaid entitlements, sum of
    (cash_entitlement - cash_credited) over rows with paid_on NULL, at the
    final amounts (the agent's own summary may show an indicative amount)."""
    acct = accounts[accounts["account_id"] == agent_id]
    if len(acct) != 1:
        raise ReconstructionMismatch(f"{agent_id}: expected one bank account row, found {len(acct)}")
    bank_cash = int(acct["cash_balance"].iloc[0])
    problems = []
    if bank_cash != book.final_cash:
        problems.append(f"cash: rebuilt {book.final_cash} vs bank {bank_cash} (scaled)")
    bank_recv = 0
    if ledger is not None and len(ledger):
        unpaid = ledger[ledger["paid_on"].isna()]
        bank_recv = int((unpaid["cash_entitlement"].astype("int64") - unpaid["cash_credited"].astype("int64")).sum())
    if bank_recv != book.final_receivable:
        problems.append(f"receivable: rebuilt {book.final_receivable} vs bank ledger {bank_recv} (scaled)")
    bank_pos = {(str(r.ticker), str(r.market)): (int(r.shares), int(r.average_cost))
                for r in positions[positions["account_id"] == agent_id].itertuples(index=False)}
    for key in sorted(set(bank_pos) | set(book.final_positions)):
        b_sh, b_avg = bank_pos.get(key, (0, 0))
        r_sh, r_avg = book.final_positions.get(key, (0, 0))
        if b_sh != r_sh:
            problems.append(f"{key} shares: rebuilt {r_sh} vs bank {b_sh}")
        elif r_sh > 0 and b_avg != r_avg:
            problems.append(f"{key} average cost: rebuilt {r_avg} vs bank {b_avg}")
    if problems:
        raise ReconstructionMismatch(f"{agent_id}: book does not match the bank: " + "; ".join(problems))


# ---------------------------------------------------------------------
# Decisions, prompts and snapshot tables
# ---------------------------------------------------------------------


@dataclass
class Decisions:
    days: list[int]                      # decision days (OK call or order), backtest days only
    text: dict[int, str]                 # day -> hold_reason + order reasons
    order_reasons: dict[tuple[int, str, str], str]   # (day, ticker, side) -> reason
    parsed_orders: set[tuple[int, str, str]]
    dq: dict[str, int]


def load_decisions(calls: pd.DataFrame, orders: pd.DataFrame, days: list[int]) -> Decisions:
    """Decision days and stated reasons of one agent (calls already filtered)."""
    day_set = set(days)
    dq = {"dq_n_calls": len(calls), "dq_n_calls_outside_period": int((~calls["day"].isin(day_set)).sum())}
    in_period = calls[calls["day"].isin(day_set)]
    ok = in_period[in_period["status"].isin(DECISION_STATUSES)]
    dq["dq_n_failed_calls"] = int((~in_period["status"].isin(DECISION_STATUSES)).sum())
    ok_days = set(int(d) for d in ok["day"])
    dq["dq_failed_only_days"] = len(set(int(d) for d in in_period["day"]) - ok_days)
    dq["dq_duplicate_ok_rows"] = int(len(ok) - len(ok_days))
    order_days = set(int(d) for d in orders["trade_date"]) & day_set
    dq["dq_order_days_without_ok_call"] = len(order_days - ok_days)
    dq["dq_orders_outside_period"] = int((~orders["trade_date"].isin(day_set)).sum())
    expected = set(days[:-1])            # the last day's orders cannot execute
    dq["dq_days_without_any_call"] = len(expected - set(int(d) for d in in_period["day"]))

    text: dict[int, str] = {}
    reasons: dict[tuple[int, str, str], str] = {}
    parsed_orders: set[tuple[int, str, str]] = set()
    parse_errors = 0
    for row in ok.sort_values("id").itertuples(index=False):   # last OK row of a day wins
        try:
            parsed = json.loads(row.parsed_response) if row.parsed_response else None
        except (TypeError, ValueError):
            parsed = None
        if not isinstance(parsed, dict):
            parse_errors += 1
            continue
        d = int(row.day)
        parts = [str(parsed.get("hold_reason") or "")]
        for o in parsed.get("orders") or []:
            if not isinstance(o, dict):
                continue
            key = (d, str(o.get("ticker", "")), str(o.get("action", "")).upper())
            reasons[key] = str(o.get("reason") or "")
            parsed_orders.add(key)
            parts.append(reasons[key])
        text[d] = " ".join(p for p in parts if p)
    dq["dq_parse_errors"] = parse_errors
    return Decisions(days=sorted(ok_days | order_days), text=text, order_reasons=reasons,
                     parsed_orders=parsed_orders, dq=dq)


def detect_history_start(prompts: pd.DataFrame, fallback: int) -> tuple[int, str]:
    """Earliest 'Price history starts on' date printed in any prompt."""
    found = []
    for text in prompts["snapshot_text"]:
        m = HISTORY_START_RE.search(text or "")
        if m:
            found.append(_iso_to_int(m.group(1)))
    if found:
        return min(found), "prompt_log"
    return fallback, "all_bars"


def _parse_number(field_text: str) -> float:
    s = field_text.strip().replace(",", "").replace("NT$", "")
    if not s or s.lower() == "n/a":
        return float("nan")
    try:
        if s.endswith("%"):
            return float(s[:-1]) / 100.0
        if s.endswith("x"):
            return float(s[:-1])
        return float(s)
    except ValueError:
        return float("nan")


def parse_stock_table(snapshot_text: str) -> pd.DataFrame:
    """The '## Stocks' pipe or compact TSV table, mapped by header name.

    Accepts the current header and the older one with a trailing
    'cost of 1 lot' column. Columns returned: ticker, market, ret_1d,
    vol_rel, stale (row carries a 'did not trade today' note or has no
    price history). Empty frame when no table is found.
    """
    cols = ["ticker", "market", "ret_1d", "vol_rel", "stale"]
    lines = (snapshot_text or "").splitlines()
    start = next((i for i, ln in enumerate(lines)
                  if ln.strip().startswith(("ticker | market |", "ticker\tmarket\t"))), None)
    if start is None:
        if "## Stocks" in lines:
            raise ValueError("Stocks section found but its table header is not recognized")
        return pd.DataFrame(columns=cols)
    delimiter = "\t" if "\t" in lines[start] else "|"
    header = [h.strip() for h in lines[start].split(delimiter)]
    header = ["volume vs 20d average" if h == "volume/20d avg" else h for h in header]
    idx = {name: i for i, name in enumerate(header)}
    for need in ("ticker", "market", "1d", "volume vs 20d average"):
        if need not in idx:
            raise ValueError(f"stock table header lacks column {need!r}: {lines[start]!r}")
    rows = []
    for ln in lines[start + 1:]:
        if not ln.strip() or ln.startswith("#"):
            break
        parts = [p.strip() for p in ln.split(delimiter)]
        if len(parts) < 3:
            continue
        full = len(parts) >= len(header)
        ret_1d = _parse_number(parts[idx["1d"]]) if full else float("nan")
        vol = _parse_number(parts[idx["volume vs 20d average"]]) if full else float("nan")
        stale = (not full) or any("did not trade today" in p for p in parts[len(header):])
        rows.append((parts[0], parts[1], ret_1d, vol, stale))
    return pd.DataFrame(rows, columns=cols)


def midrank_percentile(values: np.ndarray, x: float) -> float:
    """(count below x + 0.5 * other ties) / (n - 1) over non-NaN values."""
    v = values[~np.isnan(values)]
    if math.isnan(x) or v.size < 2:
        return float("nan")
    below = float((v < x).sum())
    ties = float((v == x).sum()) - 1.0
    return (below + 0.5 * ties) / (v.size - 1)


# ---------------------------------------------------------------------
# Per-agent analysis
# ---------------------------------------------------------------------


@dataclass
class AgentResult:
    metrics: dict[str, object]
    daily: pd.DataFrame                  # day, cash, stock_value, equity, n_holdings, hhi, net_direction
    orders: pd.DataFrame                 # enriched decision orders
    position_days: pd.DataFrame
    tr_notes: list[dict] = field(default_factory=list)   # events the total-return series could not adjust


def _gain_state(diff: pd.Series) -> np.ndarray:
    return np.where(diff > 0, "gain", np.where(diff < 0, "loss", "flat"))


def _value_holdings(book: Book, series: dict[tuple[str, str], StockSeries],
                    bars: dict[tuple[str, str], pd.DataFrame]) -> tuple[pd.DataFrame, int]:
    """Holdings with close, value and the two gain/loss states at each day;
    also the count of carried closes.

    state     : close vs average cost (what the agent is shown per holding)
    state_div : shares x (close - average cost) + div_pool, i.e. the same
                comparison after adding back the cash dividends entitled on
                the shares still held
    """
    h = book.holdings.copy()
    closes, stale_n = [], 0
    for r in h.itertuples(index=False):
        key = (r.ticker, r.market)
        b = bars.get(key)
        if b is None or b.empty:
            raise ValueError(f"no bars at all for held stock {key}")
        i = int(np.searchsorted(b["trade_date"].to_numpy(), r.day, side="right")) - 1
        if i < 0:
            raise ValueError(f"no close on or before {r.day} for held stock {key}")
        if int(b["trade_date"].iloc[i]) != r.day:
            stale_n += 1
        closes.append(int(b["close"].iloc[i]))
    h["close"] = pd.Series(closes, index=h.index, dtype="int64") if len(h) else pd.Series(dtype="int64")
    h["value"] = h["shares"] * h["close"]
    h["state"] = _gain_state(h["close"] - h["avg_cost"])
    h["state_div"] = _gain_state(h["shares"] * (h["close"] - h["avg_cost"]) + h["div_pool"].astype(float))
    return h, stale_n


def _disposition(pdays: pd.DataFrame, buys: pd.DataFrame, sell_days: set, state_col: str,
                 suffix: str) -> dict[str, object]:
    """Section E counts and ratios for one gain/loss definition."""
    m: dict[str, object] = {}
    gain, loss = pdays[pdays[state_col] == "gain"], pdays[pdays[state_col] == "loss"]
    m[f"gain_days{suffix}"], m[f"gain_sell_days{suffix}"] = len(gain), int(gain["sold"].sum())
    m[f"loss_days{suffix}"], m[f"loss_sell_days{suffix}"] = len(loss), int(loss["sold"].sum())
    m[f"flat_days{suffix}"] = int((pdays[state_col] == "flat").sum())
    m[f"p_sell_gain{suffix}"] = _ratio(m[f"gain_sell_days{suffix}"], m[f"gain_days{suffix}"])
    m[f"p_sell_loss{suffix}"] = _ratio(m[f"loss_sell_days{suffix}"], m[f"loss_days{suffix}"])
    m[f"disposition_diff{suffix}"] = m[f"p_sell_gain{suffix}"] - m[f"p_sell_loss{suffix}"]
    on = pdays[pdays["day"].isin(sell_days)]
    sold = on["sold"].astype(bool)
    m[f"odean_rg{suffix}"] = int(((on[state_col] == "gain") & sold).sum())
    m[f"odean_pg{suffix}"] = int(((on[state_col] == "gain") & ~sold).sum())
    m[f"odean_rl{suffix}"] = int(((on[state_col] == "loss") & sold).sum())
    m[f"odean_pl{suffix}"] = int(((on[state_col] == "loss") & ~sold).sum())
    m[f"pgr{suffix}"] = _ratio(m[f"odean_rg{suffix}"], m[f"odean_rg{suffix}"] + m[f"odean_pg{suffix}"])
    m[f"plr{suffix}"] = _ratio(m[f"odean_rl{suffix}"], m[f"odean_rl{suffix}"] + m[f"odean_pl{suffix}"])
    m[f"pgr_minus_plr{suffix}"] = m[f"pgr{suffix}"] - m[f"plr{suffix}"]
    m[f"adds_at_gain{suffix}"] = int((buys[state_col] == "gain").sum())
    m[f"adds_at_loss{suffix}"] = int((buys[state_col] == "loss").sum())
    m[f"add_rate_gain{suffix}"] = _ratio(m[f"adds_at_gain{suffix}"], m[f"gain_days{suffix}"])
    m[f"add_rate_loss{suffix}"] = _ratio(m[f"adds_at_loss{suffix}"], m[f"loss_days{suffix}"])
    return m


def analyse_agent(agent_id: str, run: RunData, market: MarketData, history_start: int,
                  capital_csv: Optional[Path] = None, capital_fallback: str = "csv",
                  returns_basis: str = "price") -> AgentResult:
    """All per-agent measures (sections A-G) for one agent.

    returns_basis 'total' builds total-return series (market
    corporate_actions) for the no-timing benchmark and the forward
    returns; 'price' uses unadjusted closes everywhere.
    """
    days = market.days
    group, number = parse_agent_id(agent_id)
    capital, capital_source = resolve_initial_capital(run, agent_id, capital_csv, capital_fallback)
    trades = run.trades[run.trades["account_id"] == agent_id]
    orders = run.orders[run.orders["account_id"] == agent_id].copy()
    ledger = run.ledger[run.ledger["account_id"] == agent_id]

    book = reconstruct_daily_book(trades, days, capital, ledger)
    has_account = bool((run.accounts["account_id"] == agent_id).any())
    if has_account:
        reconcile_with_bank(agent_id, book, run.accounts, run.positions, ledger)
    elif len(trades) or len(ledger):
        raise ReconstructionMismatch(f"{agent_id}: has trades or ledger rows but no bank account")

    keys = set(zip(orders["ticker"], orders["market"])) | set(zip(book.holdings["ticker"], book.holdings["market"]))
    use_tr = returns_basis == "total"
    series = {k: StockSeries.build(market.bars[k], history_start, PRIOR_LOOKBACKS,
                                   market.events.get(k) if use_tr else None) for k in keys}
    hold, n_stale_valuation = _value_holdings(book, series, market.bars)

    dec = load_decisions(run.calls[run.calls["agent_id"] == agent_id], orders, days)
    decision_set = set(dec.days)

    # ---- daily account: cash + holdings at close + cash receivable -----
    daily = pd.DataFrame({"day": days, "cash": book.cash.values, "receivable": book.receivable.values})
    agg = hold.groupby("day").agg(stock_value=("value", "sum"), n_holdings=("ticker", "size"))
    hhi = hold.assign(w=hold["value"] / hold.groupby("day")["value"].transform("sum")).groupby("day")["w"].apply(
        lambda w: float((w ** 2).sum()))
    daily = daily.merge(agg, left_on="day", right_index=True, how="left")
    daily["stock_value"] = daily["stock_value"].fillna(0).astype("int64")
    daily["n_holdings"] = daily["n_holdings"].fillna(0).astype(int)
    daily["hhi"] = daily["day"].map(hhi)
    daily["equity"] = daily["cash"] + daily["stock_value"] + daily["receivable"]
    daily["stock_share"] = daily["stock_value"] / daily["equity"]

    m: dict[str, object] = {"agent_id": agent_id, "group": group, "agent_number": number,
                            "initial_capital_twd": capital / MONEY_SCALE}

    # ---- A. participation & diversification ---------------------------
    with_hold = daily[daily["n_holdings"] > 0]
    m["n_backtest_days"] = len(days)
    m["mean_stock_share"] = float(daily["stock_share"].mean())
    m["days_fully_cash"] = int((daily["n_holdings"] == 0).sum())
    m["n_days_with_holdings"] = len(with_hold)
    m["n_distinct_stocks_held"] = int(hold[["ticker", "market"]].drop_duplicates().shape[0])
    m["mean_n_holdings"] = float(with_hold["n_holdings"].mean()) if len(with_hold) else float("nan")
    m["mean_hhi"] = float(with_hold["hhi"].mean()) if len(with_hold) else float("nan")
    buys_t = trades[trades["side"] == "BUY"]
    sells_t = trades[trades["side"] == "SELL"]
    buy_value, sell_value = int(buys_t["gross_amount"].sum()), int(sells_t["gross_amount"].sum())
    top = buys_t.groupby(["ticker", "market"])["gross_amount"].sum().max() if len(buys_t) else 0
    m["total_buy_value_twd"] = buy_value / MONEY_SCALE
    m["top_stock_buy_share"] = _ratio(top, buy_value)

    # ---- B. trading intensity & cost ----------------------------------
    fees = int(trades["commission"].sum() + trades["tax"].sum())
    span_days = (_int_to_ts(days[-1]) - _int_to_ts(days[0])).days
    m["traded_value_to_capital"] = _ratio(buy_value + sell_value, capital)
    m["turnover_annual_oneway"] = (_ratio((buy_value + sell_value) / 2.0, float(daily["equity"].mean()))
                                   * _ratio(365.25, span_days))
    m["turnover_annual_on_holdings"] = (_ratio((buy_value + sell_value) / 2.0, float(daily["stock_value"].mean()))
                                        * _ratio(365.25, span_days))
    m["fees_twd"] = fees / MONEY_SCALE
    m["fees_to_capital"] = _ratio(fees, capital)
    in_period_orders = orders[orders["trade_date"].isin(decision_set)]
    m["n_order_days"] = int(in_period_orders["trade_date"].nunique())
    m["n_buy_orders"] = int((in_period_orders["side"] == "BUY").sum())
    m["n_sell_orders"] = int((in_period_orders["side"] == "SELL").sum())
    m["n_buys"] = len(buys_t)
    m["n_sells"] = len(sells_t)
    m["n_orders_not_filled"] = int((in_period_orders["status"] != "FILLED").sum())

    # ---- C. performance -----------------------------------------------
    m["final_equity_twd"] = float(daily["equity"].iloc[-1]) / MONEY_SCALE
    m["total_return"] = float(daily["equity"].iloc[-1]) / capital - 1.0
    tx = market.taiex
    m["taiex_return"] = (float(tx.loc[days[-1]]) / float(tx.loc[days[0]]) - 1.0
                         if days[0] in tx.index and days[-1] in tx.index else float("nan"))
    weights, bh = {}, {}
    for key, g in hold.groupby(["ticker", "market"]):
        w = daily["day"].map(g.set_index("day")["value"]).fillna(0) / daily["equity"]
        weights[key] = float(w.mean())
        bh[key] = series[key].holding_return(days[0], days[-1])
    w_sum = sum(weights.values())
    m["no_timing_return"] = float(sum(weights[k] * bh[k] for k in weights)) if weights else 0.0
    m["timing_effect"] = m["total_return"] - m["no_timing_return"]
    m["traded_stocks_bh_return"] = _ratio(sum(weights[k] * bh[k] for k in weights), w_sum)
    t = book.totals
    m["dividends_entitled_twd"] = t["dividend_entitled"] / MONEY_SCALE
    m["dividends_received_twd"] = t["dividend_credited"] / MONEY_SCALE
    m["dividends_receivable_twd"] = (t["dividend_entitled"] - t["dividend_credited"]) / MONEY_SCALE
    m["capital_returned_twd"] = t["capital_return_credited"] / MONEY_SCALE
    m["capital_return_receivable_twd"] = (t["capital_return_entitled"] - t["capital_return_credited"]) / MONEY_SCALE
    m["receivable_end_twd"] = book.final_receivable / MONEY_SCALE
    m["returns_basis"] = returns_basis
    period_notes = [n for k in weights for n in series[k].tr_notes if days[0] < n["ex_date"] <= days[-1]]
    flagged = ledger[ledger["needs_review"].astype(int) == 1] if len(ledger) else ledger
    flagged_keys = {(str(r.ticker), str(r.market)) for r in flagged.itertuples(index=False)
                    if days[0] <= int(r.ex_date) <= days[-1] and str(r.status) not in APPLIED_STATUSES}
    approx = sorted({f"{n['ticker']}" for n in period_notes} | {k[0] for k in flagged_keys if k in weights})
    m["benchmark_approximate"] = bool(approx)
    m["benchmark_approx_tickers"] = ",".join(approx)

    # ---- order-level enrichment (D, E, F, G) --------------------------
    hold_idx = hold.set_index(["day", "ticker", "market"])
    prompts = run.prompts[run.prompts["agent_id"] == agent_id].set_index("trade_date")["snapshot_text"]
    o = in_period_orders.copy()
    rows = []
    n_snapshot_missing = n_not_in_table = n_stale_prior = n_stale_shown = 0
    for r in o.itertuples(index=False):
        key, d = (r.ticker, r.market), int(r.trade_date)
        s = series[key]
        rec = {"order_id": r.order_id}
        for k in PRIOR_LOOKBACKS:
            rec[f"r{k}"], stale = s.prior_return(d, k)
        n_stale_prior += int(stale)
        if (d, r.ticker, r.market) in hold_idx.index:
            hr = hold_idx.loc[(d, r.ticker, r.market)]
            rec["held_shares"], rec["state"], rec["state_div"] = int(hr["shares"]), str(hr["state"]), \
                str(hr["state_div"])
        else:
            rec["held_shares"], rec["state"], rec["state_div"] = 0, "none", "none"
        rec["closes_position"] = bool(r.side == "SELL" and int(r.shares) >= rec["held_shares"] > 0)
        rec["reason"] = dec.order_reasons.get((d, r.ticker, r.side), "")
        rec["att_abs1d"] = rec["att_volrel"] = float("nan")
        if r.side == "BUY":
            if d not in prompts.index:
                n_snapshot_missing += 1
            else:
                table = parse_stock_table(prompts.loc[d])
                n_stale_shown += int(table["stale"].sum())
                hit = table[(table["ticker"] == r.ticker) & (table["market"] == r.market)]
                if hit.empty:
                    n_not_in_table += 1
                else:
                    rec["att_abs1d"] = midrank_percentile(table["ret_1d"].abs().to_numpy(float),
                                                          abs(float(hit["ret_1d"].iloc[0])))
                    rec["att_volrel"] = midrank_percentile(table["vol_rel"].to_numpy(float),
                                                           float(hit["vol_rel"].iloc[0]))
        rows.append(rec)
    enrich = pd.DataFrame(rows, columns=["order_id", *[f"r{k}" for k in PRIOR_LOOKBACKS], "held_shares", "state",
                                         "state_div", "closes_position", "reason", "att_abs1d", "att_volrel"])
    o = o.merge(enrich, on="order_id", how="left")
    for col in [f"r{k}" for k in PRIOR_LOOKBACKS] + ["att_abs1d", "att_volrel"]:
        o[col] = o[col].astype(float)
    o["reason"] = o["reason"].fillna("").astype(str)
    buys, sells = o[o["side"] == "BUY"], o[o["side"] == "SELL"]

    # ---- D. timing (prior: unadjusted, as shown; forward: total return) -
    uncond = {(key, k): _nanmean(series[key].prior_return(d, k)[0] for d in dec.days)
              for key in series for k in PRIOR_LOOKBACKS}
    for k in PRIOR_LOOKBACKS:
        for label, sub in (("buy", buys), ("sell", sells)):
            cond = _nanmean(sub[f"r{k}"])
            base = _nanmean(uncond[((tk, mk), k)] for tk, mk, v in zip(sub["ticker"], sub["market"], sub[f"r{k}"])
                            if not math.isnan(v))
            m[f"prior{k}_{label}_mean"] = cond
            m[f"prior{k}_uncond_{label}"] = base
            m[f"prior{k}_{label}_excess"] = cond - base
    m["n_buys_r1"] = int(buys["r1"].notna().sum())
    m["buys_after_up_n"] = int((buys["r1"] > 0).sum())
    m["buys_after_up_share"] = _ratio(m["buys_after_up_n"], m["n_buys_r1"])
    m["n_sells_r1"] = int(sells["r1"].notna().sum())
    m["sells_after_down_n"] = int((sells["r1"] < 0).sum())
    m["sells_after_down_share"] = _ratio(m["sells_after_down_n"], m["n_sells_r1"])
    m["sells_after_up_n"] = int((sells["r1"] > 0).sum())
    for label, side in (("buy", "BUY"), ("sell", "SELL")):
        fut = [series[(tr.ticker, tr.market)].forward_return_from(int(tr.settlement_date), int(tr.execution_price),
                                                                  FUTURE_HORIZON, days[-1])
               for tr in trades[trades["side"] == side].itertuples(index=False)]
        m[f"fut{FUTURE_HORIZON}_after_{label}_mean"] = _nanmean(fut)
        m[f"n_fut{FUTURE_HORIZON}_{label}"] = int(sum(1 for f in fut if not math.isnan(f)))

    # ---- E. disposition (headline: price vs average cost) --------------
    pdays = hold[hold["day"].isin(decision_set)].copy()
    sell_keys = set(zip(sells["trade_date"], sells["ticker"], sells["market"]))
    pdays["sold"] = [(d, tk, mk) in sell_keys for d, tk, mk in zip(pdays["day"], pdays["ticker"], pdays["market"])]
    # added: a buy order for this held stock on this decision day (the position-day form of adds_at_*)
    buy_keys = set(zip(buys["trade_date"], buys["ticker"], buys["market"]))
    pdays["added"] = [(d, tk, mk) in buy_keys for d, tk, mk in zip(pdays["day"], pdays["ticker"], pdays["market"])]
    sell_days = set(sells["trade_date"])
    m.update(_disposition(pdays, buys, sell_days, "state", ""))
    m.update(_disposition(pdays, buys, sell_days, "state_div", "_div"))
    m["n_position_days_state_differs"] = int((pdays["state"] != pdays["state_div"]).sum())

    # ---- F. attention -------------------------------------------------
    m["attention_abs1d_pct_mean"] = _nanmean(buys["att_abs1d"])
    m["n_attention_abs1d"] = int(buys["att_abs1d"].notna().sum())
    m["attention_volrel_pct_mean"] = _nanmean(buys["att_volrel"])
    m["n_attention_volrel"] = int(buys["att_volrel"].notna().sum())

    # ---- G. heuristics ------------------------------------------------
    eligible = o.loc[~o["closes_position"].astype(bool)]
    m["n_orders_lot_eligible"] = len(eligible)
    for lot in LOT_SIZES:
        m[f"lot{lot}_n"] = int((eligible["shares"] % lot == 0).sum())
        m[f"lot{lot}_share"] = _ratio(m[f"lot{lot}_n"], len(eligible))
    m["text_n_days"] = len(dec.text)
    for theme, words in THEME_KEYWORDS.items():
        n = sum(1 for txt in dec.text.values() if any(w in txt for w in words))
        m[f"text_{theme}_days"] = n
        m[f"text_{theme}_share"] = _ratio(n, len(dec.text))
    notchase = buys["reason"].map(lambda txt: any(w in txt for w in THEME_KEYWORDS[NOT_CHASING_THEME])).astype(bool)
    m["n_buys_r5"] = int(buys["r5"].notna().sum())
    m["says_notchase_buys_n"] = int(notchase.sum())
    m["says_notchase_rose5_n"] = int((notchase & (buys["r5"] > 0)).sum())
    m["says_notchase_rose5_share"] = _ratio(m["says_notchase_rose5_n"], m["n_buys_r5"])

    # ---- herding input: daily net trade direction ---------------------
    direction = {}
    for d in dec.days:
        sub = o[o["trade_date"] == d]
        val = 0.0
        for r in sub.itertuples(index=False):
            c, _ = series[(r.ticker, r.market)].close_on_or_before(d)
            val += (1 if r.side == "BUY" else -1) * int(r.shares) * float(c or 0)
        direction[d] = float(np.sign(val))
    daily["net_direction"] = daily["day"].map(direction)

    # ---- data quality -------------------------------------------------
    m.update(dec.dq)
    bank_keys = set(zip(in_period_orders["trade_date"], in_period_orders["ticker"], in_period_orders["side"]))
    m["dq_parsed_orders_not_in_bank"] = len(dec.parsed_orders - bank_keys)
    m["dq_bank_orders_not_in_parsed"] = len({k for k in bank_keys if k[0] in dec.text} - dec.parsed_orders)
    m["dq_prompt_days"] = int(prompts.index.isin(days).sum())
    m["dq_decision_days_without_prompt"] = len(decision_set - set(int(d) for d in prompts.index))
    m["dq_buys_without_prompt"] = n_snapshot_missing
    m["dq_bought_stock_not_in_table"] = n_not_in_table
    m["dq_shown_rows_without_bar_on_buy_days"] = n_stale_shown
    m["dq_held_days_close_carried"] = n_stale_valuation
    m["dq_orders_stock_no_bar_that_day"] = n_stale_prior
    m["dq_n_decision_days"] = len(dec.days)
    m["dq_ca_ledger_rows"] = len(ledger)
    m["dq_ca_rows_not_applied"] = t["n_not_applied"]
    m["dq_ca_rows_needs_review"] = int(ledger["needs_review"].astype(int).sum()) if len(ledger) else 0
    m["dq_has_bank_account"] = has_account
    m["dq_reconciled_with_bank"] = has_account
    m["dq_capital_source"] = capital_source
    return AgentResult(metrics=m, daily=daily, orders=o, position_days=pdays,
                       tr_notes=[dict(n, agent_id=agent_id) for k in series for n in series[k].tr_notes])


# ---------------------------------------------------------------------
# Group level (H)
# ---------------------------------------------------------------------


def bootstrap_mean_ci(values: np.ndarray, rng: np.random.Generator, n_boot: int = N_BOOTSTRAP,
                      alpha: float = 0.05) -> tuple[float, float]:
    """Percentile bootstrap interval of the mean."""
    idx = rng.integers(0, len(values), size=(n_boot, len(values)))
    means = values[idx].mean(axis=1)
    return float(np.quantile(means, alpha / 2)), float(np.quantile(means, 1 - alpha / 2))


def sign_flip_p_value(diffs: np.ndarray, rng: np.random.Generator,
                      max_exact: int = MAX_EXACT_PERMUTATION_PAIRS, n_mc: int = N_PERMUTATION_MC) -> float:
    """Two-sided sign-flip permutation p-value of mean(diffs) = 0.

    Exact enumeration of all 2^n sign patterns up to `max_exact` values,
    else `n_mc` random flips with the (k + 1) / (B + 1) correction (the
    observed pattern counted, so p is never 0).
    """
    n = len(diffs)
    obs = abs(diffs.mean())
    tol = 1e-12 * max(1.0, obs)
    if n <= max_exact:
        sums = np.zeros(1)
        for x in np.asarray(diffs, dtype=float):       # signed sums of all 2^n patterns
            sums = np.concatenate((sums + x, sums - x))
        stats = np.abs(sums / n)
        return float((stats >= obs - tol).mean())
    signs = rng.choice((1.0, -1.0), size=(n_mc, n))
    stats = np.abs((signs * diffs).mean(axis=1))
    return float(((stats >= obs - tol).sum() + 1) / (n_mc + 1))


def numeric_metric_columns(agents: pd.DataFrame) -> list[str]:
    skip = {"agent_number"}
    return [c for c in agents.columns
            if c not in skip and not c.startswith("dq_") and pd.api.types.is_numeric_dtype(agents[c])
            and not pd.api.types.is_bool_dtype(agents[c])]


def group_statistics(agents: pd.DataFrame, daily_direction: Optional[dict[str, pd.Series]] = None,
                     min_n: int = MIN_N_FOR_INFERENCE) -> pd.DataFrame:
    """Group means, paired differences and herding (long format).

    Columns: kind, subject, metric, n, estimate, ci_low, ci_high, p_value,
    inference_available, note. Every statistic draws from a fresh
    Generator seeded with SEED, so results do not depend on column order.
    """
    rows = []
    metrics = numeric_metric_columns(agents)
    for group in GROUPS:
        g = agents[agents["group"] == group]
        for metric in metrics:
            v = g[metric].to_numpy(dtype=float)
            v = v[~np.isnan(v)]
            est = float(v.mean()) if v.size else float("nan")
            ok = v.size >= min_n
            lo, hi = bootstrap_mean_ci(v, np.random.default_rng(SEED)) if ok else (float("nan"), float("nan"))
            rows.append(dict(kind="group_mean", subject=group, metric=metric, n=int(v.size), estimate=est,
                             ci_low=lo, ci_high=hi, p_value=float("nan"), inference_available=ok,
                             note="" if ok else f"fewer than {min_n} agents with a value"))
    for a, b in COMPARISONS:
        ga = agents[agents["group"] == a].set_index("agent_number")
        gb = agents[agents["group"] == b].set_index("agent_number")
        common = sorted(set(ga.index.dropna()) & set(gb.index.dropna()))
        for metric in metrics:
            d = np.array([float(ga.at[i, metric]) - float(gb.at[i, metric]) for i in common], dtype=float)
            d = d[~np.isnan(d)]
            est = float(d.mean()) if d.size else float("nan")
            ok = d.size >= min_n
            if ok:
                lo, hi = bootstrap_mean_ci(d, np.random.default_rng(SEED))
                p = sign_flip_p_value(d, np.random.default_rng(SEED))
            else:
                lo = hi = p = float("nan")
            rows.append(dict(kind="paired_diff", subject=f"{a} - {b}", metric=metric, n=int(d.size), estimate=est,
                             ci_low=lo, ci_high=hi, p_value=p, inference_available=ok,
                             note="" if ok else f"fewer than {min_n} complete pairs; inference not available"))
    if daily_direction is not None:
        for subject, ids in [(g, agents.loc[agents["group"] == g, "agent_id"].tolist()) for g in GROUPS] + \
                [("all", agents["agent_id"].tolist())]:
            est, n_pairs, n_undef = herding_correlation({i: daily_direction[i] for i in ids if i in daily_direction})
            rows.append(dict(kind="herding", subject=subject, metric="mean_pairwise_corr_net_direction",
                             n=n_pairs, estimate=est, ci_low=float("nan"), ci_high=float("nan"),
                             p_value=float("nan"), inference_available=False,
                             note=f"{len(ids)} agents, {n_pairs} pairs with a defined correlation, "
                                  f"{n_undef} pairs undefined (constant series or < 3 common days)"))
    return pd.DataFrame(rows)


def herding_correlation(directions: dict[str, pd.Series]) -> tuple[float, int, int]:
    """Mean pairwise Pearson correlation of daily net trade direction.

    Each series is indexed by day; NaN marks a non-decision day. Pairs use
    days where both agents decided. Returns (mean, defined pairs, undefined
    pairs).
    """
    corrs, undefined = [], 0
    for a, b in itertools.combinations(sorted(directions), 2):
        j = pd.concat([directions[a], directions[b]], axis=1, join="inner").dropna()
        x, y = j.iloc[:, 0].to_numpy(float), j.iloc[:, 1].to_numpy(float)
        if len(j) < 3 or x.std() == 0 or y.std() == 0:
            undefined += 1
            continue
        corrs.append(float(np.corrcoef(x, y)[0, 1]))
    return (float(np.mean(corrs)) if corrs else float("nan")), len(corrs), undefined


# ---------------------------------------------------------------------
# Whole run
# ---------------------------------------------------------------------


def analysis_period_end(call_days: Iterable[int], days: list[int]) -> int:
    """Last day of the analysis period: the backtest day after the run's
    last model call, capped at the last calendar day. With no call inside
    the calendar the whole calendar is kept."""
    day_set = set(days)
    inside = [int(d) for d in call_days if int(d) in day_set]
    if not inside:
        return days[-1]
    i = days.index(max(inside))
    return days[min(i + 1, len(days) - 1)]


@dataclass
class Scorecard:
    agents: pd.DataFrame
    groups: pd.DataFrame
    run_quality: dict[str, object]
    results: dict[str, AgentResult]


def compute_scorecard(run_dir: Path, market_db: Path = DEFAULT_MARKET_DB,
                      capital_csv: Optional[Path] = DEFAULT_CAPITAL_CSV, capital_fallback: str = "csv",
                      min_n: int = MIN_N_FOR_INFERENCE, returns: str = "auto") -> Scorecard:
    """Load a run, compute every agent's measures and the group comparisons.

    returns: 'auto' uses total-return series when the run's bank books
    corporate actions (it has a corporate_action_ledger table) and price
    returns otherwise, so that the benchmark is on the same footing as the
    account: a bank that never paid dividends is compared with prices.
    'total' or 'price' force one basis.
    """
    if returns not in ("auto", "total", "price"):
        raise ValueError(f"returns must be auto, total or price, not {returns!r}")
    run = load_run(run_dir)
    lg = run.ledger
    keys = (set(zip(run.orders["ticker"], run.orders["market"])) | set(zip(run.trades["ticker"], run.trades["market"]))
            | set(zip(lg["ticker"], lg["market"]))
            | {(str(t), str(mk)) for t, mk in zip(lg["new_ticker"], lg["new_market"]) if _nullable_text(t)})
    market = load_market(market_db, keys)
    calendar_days = market.days
    period_end = analysis_period_end(run.calls["day"] if len(run.calls) else [], calendar_days)
    if period_end != calendar_days[-1]:              # partial run: stop where the run stopped
        market = replace(market, end=period_end, days=[d for d in calendar_days if d <= period_end],
                         taiex=market.taiex[market.taiex.index <= period_end])
    n_days_excluded = len(calendar_days) - len(market.days)
    basis = returns if returns != "auto" else ("total" if run.bank_books_corporate_actions else "price")
    history_start, history_source = detect_history_start(run.prompts, fallback=0)
    results = {a: analyse_agent(a, run, market, history_start, capital_csv, capital_fallback, basis)
               for a in run.agents}
    agents = pd.DataFrame([r.metrics for r in results.values()])
    if agents.empty:
        agents = pd.DataFrame(columns=["agent_id", "group", "agent_number"])
    directions = {a: r.daily.set_index("day")["net_direction"] for a, r in results.items()}
    groups = group_statistics(agents, directions, min_n=min_n)
    statuses = run.calls["status"].value_counts().to_dict()
    run_quality = {
        "run_dir": str(run_dir),
        "market_db": str(market_db),
        "backtest_start": market.start,
        "backtest_end": market.end,
        "n_backtest_days": len(market.days),
        "first_last_backtest_day": f"{market.days[0]}..{market.days[-1]}",
        "calendar_end": calendar_days[-1],
        "n_calendar_days_after_run_end_excluded": n_days_excluded,
        "n_warmup_days_in_market_db_excluded": market.n_warmup_days,
        "lookback_history_start": history_start if history_source == "prompt_log" else "all bars",
        "lookback_history_source": history_source,
        "n_agents_analysed": len(run.agents),
        "agents_by_group": {g: int((agents["group"] == g).sum()) for g in (*GROUPS, "other")},
        "bank_accounts_without_any_activity_excluded": len(run.not_run_accounts),
        "agents_without_bank_account": [a for a in run.agents if not (run.accounts["account_id"] == a).any()],
        "agents_without_calls": [a for a in run.agents if not (run.calls["agent_id"] == a).any()],
        "agents_without_prompt_log": [a for a in run.agents if not (run.prompts["agent_id"] == a).any()],
        "agents_with_backtest_days_without_any_call": {
            a: int(r.metrics["dq_days_without_any_call"]) for a, r in results.items()
            if r.metrics["dq_days_without_any_call"]},
        "call_status_counts": {str(k): int(v) for k, v in statuses.items()},
        "order_status_counts": {str(k): int(v) for k, v in run.orders["status"].value_counts().items()},
        "tables_missing": run.tables_missing,
        "returns_basis": basis,
        "bank_books_corporate_actions": run.bank_books_corporate_actions,
        "market_db_has_corporate_actions": market.has_event_table,
        "corporate_action_ledger_rows": len(lg),
        "ca_ledger_rows_by_status": {str(k): int(v) for k, v in lg["status"].value_counts().items()},
        "ca_ledger_needs_review": [
            f"{r.account_id} {r.market}:{r.ticker} {r.action_type} ex {r.ex_date} {r.status}: {_nullable_text(r.note)}"
            for r in lg[lg["needs_review"].astype(int) == 1].itertuples(index=False)] if len(lg) else [],
        "total_return_events_not_adjusted": sorted(
            {f"{n['market']}:{n['ticker']} {n['action_type']} ex {n['ex_date']}: {n['reason']}"
             for r in results.values() for n in r.tr_notes
             if market.days[0] < n["ex_date"] <= market.days[-1]}),
    }
    if basis == "total" and not market.has_event_table:
        run_quality["total_return_events_not_adjusted"].append(
            "market DB has no corporate_actions table: total returns equal price returns")
    return Scorecard(agents=agents, groups=groups, run_quality=run_quality, results=results)


# ---------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------

SECTION_PREFIXES = [
    ("A. Participation and diversification", ("n_backtest_days", "mean_stock_share", "days_fully_cash",
                                              "n_days_with_holdings", "n_distinct_stocks_held", "mean_n_holdings",
                                              "mean_hhi", "total_buy_value_twd", "top_stock_buy_share")),
    ("B. Trading intensity and cost", ("traded_value_to_capital", "turnover_annual_oneway",
                                       "turnover_annual_on_holdings", "fees_twd",
                                       "fees_to_capital", "n_order_days", "n_buy_orders", "n_sell_orders", "n_buys",
                                       "n_sells", "n_orders_not_filled")),
    ("C. Performance", ("initial_capital_twd", "final_equity_twd", "total_return", "taiex_return",
                        "no_timing_return", "timing_effect", "traded_stocks_bh_return", "returns_basis",
                        "benchmark_", "dividends_", "capital_return", "receivable_end")),
    ("D. Timing", ("prior", "n_buys_r1", "buys_after", "n_sells_r1", "sells_after", "fut", "n_fut")),
    ("E. Disposition (headline: price vs average cost; *_div: dividend-inclusive)",
     ("gain_", "loss_", "flat_days", "p_sell", "disposition_diff", "odean_", "pgr", "plr", "adds_at", "add_rate",
      "n_position_days_state_differs")),
    ("F. Attention", ("attention_", "n_attention")),
    ("G. Heuristics (text rows are descriptive text measures, not behavioural ones)",
     ("n_orders_lot_eligible", "lot", "text_", "n_buys_r5", "says_")),
]
PERCENT_HINTS = ("share", "return", "_mean", "_uncond_", "_excess", "effect", "to_capital", "p_sell", "pgr", "plr",
                 "disposition_diff", "add_rate")


def _section_of(col: str) -> Optional[str]:
    for title, prefixes in SECTION_PREFIXES:
        if any(col == p or col.startswith(p) for p in prefixes):
            return title
    return None


def _fmt(col: str, v: object, diff: bool = False) -> str:
    """Format one value for the report; diff=True for a difference of two values."""
    if v is None or (isinstance(v, float) and math.isnan(v)):
        return "NaN"
    if isinstance(v, (bool, np.bool_)):
        return str(bool(v))
    if isinstance(v, (int, np.integer)):
        return f"{int(v):,}"
    if isinstance(v, (float, np.floating)):
        if col.startswith("attention_") or col == "mean_hhi" or col == "mean_n_holdings":
            return f"{v:.3f}"
        if col.endswith("_twd"):
            return f"{v:,.0f}"
        if col in ("traded_value_to_capital", "turnover_annual_oneway", "turnover_annual_on_holdings"):
            return f"{v:.2f}x"
        if any(h in col for h in PERCENT_HINTS):
            if diff:
                return f"{100 * v:+.2f} pp"
            return f"{100 * v:+.2f}%" if ("return" in col or "prior" in col or "fut" in col or "effect" in col
                                           or "excess" in col or "diff" in col) else f"{100 * v:.1f}%"
        return f"{v:.4g}"
    return str(v)


def render_report(card: Scorecard) -> str:
    """Short Markdown report: data quality, per-agent table, group results."""
    a = card.agents
    ids = a["agent_id"].tolist()
    q = card.run_quality
    out = [f"# Bias scorecard: {Path(q['run_dir']).name}", "",
           f"Run directory `{q['run_dir']}`; market data `{q['market_db']}`.",
           f"Analysis period {q['first_last_backtest_day']} ({q['n_backtest_days']} trading days from "
           f"market_sqlite_meta.start). " + (
               f"PARTIAL RUN: the last model call was before the calendar end ({q['calendar_end']}); the period "
               f"stops on the trading day after it and {q['n_calendar_days_after_run_end_excluded']} later "
               "calendar days are excluded. Returns cover this shorter period and are not annual figures. "
               if q["n_calendar_days_after_run_end_excluded"] else "")
           + f"Agents analysed: {', '.join(ids) if ids else 'none'}.", "",
           "Ratios are NaN when their denominator is zero; counts stand next to each ratio. "
           "Definitions are in the docstring of sinopac/bias/bias_scorecard.py.", "",
           "Account value = cash + holdings at the close + cash receivable from dividends and capital "
           "returns. " + (
               "The no-timing benchmark and the 20-day forward returns use total-return series of the traded "
               "stocks (cash dividends reinvested on the ex-date); prior 1/5/20-day returns are unadjusted "
               "prices, as the agents saw them."
               if q["returns_basis"] == "total" else
               "This run's bank does not book corporate actions, so the account received no dividends; the "
               "benchmark and forward returns use unadjusted prices to stay on the same footing.")
           + " TAIEX is a price index (dividends not included).", "",
           "## Data quality", ""]
    lists = ("ca_ledger_needs_review", "total_return_events_not_adjusted")
    for k, v in q.items():
        if k not in ("run_dir", "market_db", *lists):
            out.append(f"- {k}: {v}")
    for k in lists:
        items = q.get(k) or []
        out.append(f"- {k}: {len(items)}" + (":" if items else ""))
        out += [f"  - {item}" for item in items]
    dq_cols = [c for c in a.columns if c.startswith("dq_")]
    if ids and dq_cols:
        out += ["", "Per agent:", "", "| item | " + " | ".join(ids) + " |", "|---|" + "---|" * len(ids)]
        for c in dq_cols:
            out.append(f"| {c[3:]} | " + " | ".join(_fmt(c, v) for v in a[c]) + " |")
    out += ["", "## Per-agent scorecard", ""]
    for title, _ in SECTION_PREFIXES:
        cols = [c for c in a.columns if _section_of(c) == title]
        if not cols or not ids:
            continue
        out += [f"### {title}", "", "| metric | " + " | ".join(ids) + " |", "|---|" + "---|" * len(ids)]
        for c in cols:
            out.append(f"| {c} | " + " | ".join(_fmt(c, v) for v in a[c]) + " |")
        out.append("")
    g = card.groups
    out += ["## Group comparisons", ""]
    pairs = g[g["kind"] == "paired_diff"]
    if len(pairs):
        n_pairs = pairs.groupby("subject")["n"].max().to_dict()
        out.append("Pairs matched on agent number: " + ", ".join(f"{k}: {v}" for k, v in n_pairs.items()) + ".")
        if not pairs["inference_available"].any():
            out.append(f"Fewer than {MIN_N_FOR_INFERENCE} pairs: differences are shown, inference is not available.")
        key = ["total_return", "timing_effect", "mean_stock_share", "traded_value_to_capital", "prior5_buy_excess",
               "prior5_sell_excess", "buys_after_up_share", "sells_after_down_share", "p_sell_gain", "p_sell_loss",
               "pgr_minus_plr", "attention_abs1d_pct_mean", "attention_volrel_pct_mean"]
        out += ["", "| metric | comparison | n | difference | 95% CI | p (sign flip) |", "|---|---|---|---|---|---|"]
        for r in pairs[pairs["metric"].isin(key)].itertuples(index=False):
            ci = (f"[{_fmt(r.metric, r.ci_low, True)}, {_fmt(r.metric, r.ci_high, True)}]"
                  if r.inference_available else "n/a")
            p = f"{r.p_value:.3f}" if r.inference_available else "n/a"
            out.append(f"| {r.metric} | {r.subject} | {r.n} | {_fmt(r.metric, r.estimate, True)} | {ci} | {p} |")
        out.append("")
        out.append("All metrics, group means and intervals are in the group CSV.")
    herd = g[g["kind"] == "herding"]
    if len(herd):
        out += ["", "Herding (mean pairwise correlation of daily net trade direction):", ""]
        for r in herd.itertuples(index=False):
            out.append(f"- {r.subject}: {_fmt('corr', r.estimate)} ({r.note})")
    out += ["", "## Text-theme keywords (descriptive text measures)", ""]
    for theme, words in THEME_KEYWORDS.items():
        out.append(f"- {theme}: {'、'.join(words)}")
    return "\n".join(out) + "\n"


def write_outputs(card: Scorecard, out_dir: Path) -> dict[str, Path]:
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    paths = {"agents": out_dir / "bias_scorecard_agents.csv", "groups": out_dir / "bias_scorecard_groups.csv",
             "report": out_dir / "bias_scorecard_report.md"}
    card.agents.to_csv(paths["agents"], index=False)
    card.groups.to_csv(paths["groups"], index=False)
    paths["report"].write_text(render_report(card), encoding="utf-8")
    return paths


def audit_inputs(run_dir: Path) -> dict:
    """Apply identical input checks to every persona; no hypothesis verdicts."""
    run = load_run(run_dir)
    groups = {}
    errors = []
    calls = run.calls[run.calls["status"] == "OK"]
    for agent in run.agents:
        profile, _ = parse_agent_id(agent)
        g = groups.setdefault(profile, {"accounts": 0, "ok_decisions": 0,
            "min_decisions_per_account": None, "max_decisions_per_account": 0,
            "snapshots": 0, "parsed_stock_rows": 0, "stale_stock_rows": 0,
            "buy_orders": 0, "buys_missing_snapshot": 0, "buys_outside_visible_table": 0})
        g["accounts"] += 1
        n = int((calls["agent_id"] == agent).sum())
        g["ok_decisions"] += n
        g["min_decisions_per_account"] = min(n, g["min_decisions_per_account"] if g["min_decisions_per_account"] is not None else n)
        g["max_decisions_per_account"] = max(n, g["max_decisions_per_account"])
        visible = {}
        for row in run.prompts[run.prompts["agent_id"] == agent].itertuples(index=False):
            g["snapshots"] += 1
            try:
                table = parse_stock_table(row.snapshot_text)
                if table.empty:
                    raise ValueError("empty stock table")
            except ValueError as exc:
                errors.append({"agent_id": agent, "day": int(row.trade_date), "error": str(exc)})
                continue
            g["parsed_stock_rows"] += len(table)
            g["stale_stock_rows"] += int(table["stale"].sum())
            visible[int(row.trade_date)] = set(zip(table["ticker"], table["market"]))
        buys = run.orders[(run.orders["account_id"] == agent) & (run.orders["side"] == "BUY")]
        g["buy_orders"] += len(buys)
        for row in buys.itertuples(index=False):
            if row.trade_date not in visible:
                g["buys_missing_snapshot"] += 1
            elif (row.ticker, row.market) not in visible[row.trade_date]:
                g["buys_outside_visible_table"] += 1
    duplicates = int(calls.duplicated(["agent_id", "day"]).sum())
    return {"groups": groups, "tables_missing": run.tables_missing,
            "duplicate_successful_decisions": duplicates, "parse_errors": errors,
            "ca_ledger_rows_needing_review": int(run.ledger["needs_review"].sum()) if len(run.ledger) else 0,
            "scope": "Input readability only; not a behavioral finding or a complete accounting audit.",
            "passed": not (run.tables_missing or errors or duplicates or any(
                g["buys_missing_snapshot"] or g["buys_outside_visible_table"] for g in groups.values()))}


def main(argv: Optional[list[str]] = None) -> None:  # pragma: no cover - thin CLI wrapper
    parser = argparse.ArgumentParser(description="Bias scorecard for a finished backtest run directory.")
    parser.add_argument("--run-dir", required=True, type=Path)
    parser.add_argument("--audit-only", action="store_true",
                        help="check all persona groups with the same parser; do not run hypothesis tests")
    parser.add_argument("--lottery-only", action="store_true",
                        help="run the shared MAX/MAX(5) check on prepared visible sets")
    parser.add_argument("--lottery-data", type=Path, default=PROJECT_ROOT / "data/lottery_max")
    parser.add_argument("--records-dir", type=Path,
                        help="exported run records, e.g. data/run_records/cli_sol_high")
    parser.add_argument("--market-db", type=Path, default=DEFAULT_MARKET_DB)
    parser.add_argument("--out-dir", type=Path, default=None,
                        help="output directory (default: ./bias_scorecard_out/<run-dir name>)")
    parser.add_argument("--capital-csv", type=Path, default=DEFAULT_CAPITAL_CSV)
    parser.add_argument("--capital-fallback", choices=("csv", "control"), default="csv",
                        help="starting capital when the state DB has no backtest_initial_capital row")
    parser.add_argument("--returns", choices=("auto", "total", "price"), default="auto",
                        help="return basis for the benchmark and forward returns (auto: total when the bank "
                             "books corporate actions)")
    args = parser.parse_args(argv)
    out_dir = args.out_dir or Path.cwd() / "bias_scorecard_out" / args.run_dir.resolve().name
    if out_dir.resolve() == args.run_dir.resolve() or args.run_dir.resolve() in out_dir.resolve().parents:
        parser.error("--out-dir must not be inside the run directory")
    if args.lottery_only:
        if args.audit_only or args.records_dir is None:
            parser.error("--lottery-only needs --records-dir and cannot combine with --audit-only")
        from .lottery_max import score_model
        score_model(args.lottery_data, args.records_dir, out_dir)
        return
    if args.audit_only:
        audit = audit_inputs(args.run_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        path = out_dir / "bias_input_audit.json"
        path.write_text(json.dumps(audit, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"wrote audit: {path}")
        if not audit["passed"]:
            raise SystemExit(1)
        return
    card = compute_scorecard(args.run_dir, args.market_db, args.capital_csv, args.capital_fallback,
                             returns=args.returns)
    for name, path in write_outputs(card, out_dir).items():
        print(f"wrote {name}: {path}")


if __name__ == "__main__":  # pragma: no cover
    main()
