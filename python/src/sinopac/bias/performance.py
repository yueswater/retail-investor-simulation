"""
performance.py
================

Agent trading-performance analysis: annualized return, trade frequency,
"chasing highs / cutting lows" (追高殺低) indicators, transaction-cost
drag, and comparisons against a no-trade (buy-and-hold) benchmark and a
reproducible random-trading benchmark.

Expected input schemas
------------------------
`trades_df` -- one row per executed trade:
    agent_id   str
    date       str/date-like
    ticker     str
    side       str      -- 'buy' or 'sell'
    quantity   float     -- always positive (shares/units transacted)
    price      float     -- execution price
    fee        float     -- optional, total transaction cost in the same
                            currency as price*quantity (commission + tax,
                            etc.); defaults to 0 if the column is absent.

`prices_df` -- one row per (ticker, date) daily close, used for
momentum/drift windows and the no-trade benchmark:
    date   str/date-like
    ticker str
    close  float

All functions in this module operate on plain float prices -- if you are
feeding in data/normalized/daily_prices.parquet directly, cast its
`close` column (which is stored as `decimal.Decimal` for exactness) with
`.astype(float)` first.

Randomness
-----------
`random_trade_benchmark` is the only randomized function here. It takes
a required `seed` and uses `numpy.random.default_rng(seed)` exclusively
(never the global `random` module, never an unseeded generator), so
calling it twice with the same inputs and the same seed always returns
bit-identical results.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional

import numpy as np
import pandas as pd

TRADING_DAYS_PER_YEAR = 252


# ---------------------------------------------------------------------------
# Return / frequency
# ---------------------------------------------------------------------------

def annualized_return(equity_curve: pd.Series, trading_days_per_year: int = TRADING_DAYS_PER_YEAR) -> float:
    """CAGR implied by a (date-sorted) equity-value series, annualized by
    trading-day count rather than calendar days.
    """
    curve = pd.Series(equity_curve).dropna()
    if len(curve) < 2:
        raise ValueError("equity_curve needs at least 2 non-null observations")
    if curve.iloc[0] <= 0:
        raise ValueError("equity_curve's first value must be positive")
    total_growth = float(curve.iloc[-1]) / float(curve.iloc[0])
    n_periods = len(curve) - 1
    return float(total_growth ** (trading_days_per_year / n_periods) - 1.0)


@dataclass
class TradeFrequency:
    n_trades: int
    n_calendar_days: int
    trades_per_year: float
    trades_per_trading_day: float


def trade_frequency(
    trades_df: pd.DataFrame,
    start_date,
    end_date,
    trading_days_per_year: int = TRADING_DAYS_PER_YEAR,
) -> TradeFrequency:
    n_trades = len(trades_df)
    n_calendar_days = (pd.Timestamp(end_date) - pd.Timestamp(start_date)).days + 1
    if n_calendar_days <= 0:
        raise ValueError("end_date must be on or after start_date")
    n_years = n_calendar_days / 365.25
    n_trading_days = n_calendar_days * (trading_days_per_year / 365.25)
    return TradeFrequency(
        n_trades=n_trades,
        n_calendar_days=n_calendar_days,
        trades_per_year=n_trades / n_years,
        trades_per_trading_day=n_trades / n_trading_days,
    )


# ---------------------------------------------------------------------------
# Transaction cost drag
# ---------------------------------------------------------------------------

def cost_ratio(trades_df: pd.DataFrame, fee_col: str = "fee") -> float:
    """Total fees as a fraction of total gross notional traded
    (sum(fee) / sum(|quantity * price|))."""
    if trades_df.empty:
        return float("nan")
    notional = (trades_df["quantity"].abs() * trades_df["price"].abs()).sum()
    fees = trades_df[fee_col].sum() if fee_col in trades_df.columns else 0.0
    if notional == 0:
        return float("nan")
    return float(fees / notional)


# ---------------------------------------------------------------------------
# "Chasing highs / cutting lows" (追高殺低) indicators
# ---------------------------------------------------------------------------

def _sorted_ticker_series(prices_df: pd.DataFrame, ticker: str) -> tuple[np.ndarray, np.ndarray]:
    p = prices_df[prices_df["ticker"] == ticker]
    if p.empty:
        return np.array([], dtype="datetime64[ns]"), np.array([], dtype=float)
    p = p.assign(date=pd.to_datetime(p["date"])).sort_values("date")
    return p["date"].to_numpy(), p["close"].astype(float).to_numpy()


def _price_at_offset(dates: np.ndarray, closes: np.ndarray, trade_date, offset: int) -> float:
    """Trading-day-offset price lookup: find the exact row for
    `trade_date` in the ticker's sorted price series, then step `offset`
    rows (negative = before, positive = after). Returns NaN if the trade
    date isn't in the series or the offset runs off either end -- this is
    an offset in TRADING days (rows of the price table), not calendar
    days, which avoids weekend/holiday distortion.
    """
    if len(dates) == 0:
        return float("nan")
    target = np.datetime64(pd.Timestamp(trade_date))
    pos = np.searchsorted(dates, target)
    if pos >= len(dates) or dates[pos] != target:
        return float("nan")
    j = pos + offset
    if j < 0 or j >= len(dates):
        return float("nan")
    return float(closes[j])


@dataclass
class ChasingIndicators:
    n_buys: int
    n_sells: int
    pre_buy_momentum: float   # mean return over `lookback` days leading up to each buy
    pre_sell_momentum: float  # mean return over `lookback` days leading up to each sell
    post_buy_drift: float     # mean return over `horizon` days following each buy
    post_sell_drift: float    # mean return over `horizon` days following each sell


def chasing_indicator(
    trades_df: pd.DataFrame,
    prices_df: pd.DataFrame,
    lookback: int = 5,
    horizon: int = 5,
) -> ChasingIndicators:
    """Measure 追高殺低 (chase strength / panic-sell weakness) behavior:

    - `pre_buy_momentum` > 0 means the agent tends to buy *after* the
      price has already risen over the lookback window (buying high /
      momentum chasing).
    - `pre_sell_momentum` < 0 means the agent tends to sell *after* the
      price has already fallen (panic-selling into weakness / cutting
      low).
    - `post_buy_drift` / `post_sell_drift` show what happened
      subsequently (useful to see whether the chased move then reverted
      or continued).
    """
    df = trades_df.copy()
    df["side"] = df["side"].str.lower()
    df["date"] = pd.to_datetime(df["date"])

    pre_buy, post_buy, pre_sell, post_sell = [], [], [], []

    cache: dict[str, tuple[np.ndarray, np.ndarray]] = {}
    for _, row in df.iterrows():
        ticker = row["ticker"]
        if ticker not in cache:
            cache[ticker] = _sorted_ticker_series(prices_df, ticker)
        dates, closes = cache[ticker]

        p0 = _price_at_offset(dates, closes, row["date"], 0)
        p_pre = _price_at_offset(dates, closes, row["date"], -lookback)
        p_post = _price_at_offset(dates, closes, row["date"], horizon)

        pre_ret = (p0 / p_pre - 1.0) if (not np.isnan(p0) and not np.isnan(p_pre) and p_pre != 0) else np.nan
        post_ret = (p_post / p0 - 1.0) if (not np.isnan(p0) and not np.isnan(p_post) and p0 != 0) else np.nan

        if row["side"] == "buy":
            pre_buy.append(pre_ret)
            post_buy.append(post_ret)
        elif row["side"] == "sell":
            pre_sell.append(pre_ret)
            post_sell.append(post_ret)

    def _nanmean(xs):
        arr = np.array(xs, dtype=float)
        return float(np.nanmean(arr)) if arr.size and not np.all(np.isnan(arr)) else float("nan")

    return ChasingIndicators(
        n_buys=len(pre_buy),
        n_sells=len(pre_sell),
        pre_buy_momentum=_nanmean(pre_buy),
        pre_sell_momentum=_nanmean(pre_sell),
        post_buy_drift=_nanmean(post_buy),
        post_sell_drift=_nanmean(post_sell),
    )


# ---------------------------------------------------------------------------
# Benchmarks
# ---------------------------------------------------------------------------

def no_trade_benchmark(prices_df: pd.DataFrame, ticker: str, start_date, end_date) -> float:
    """Buy-and-hold return for `ticker` between the first and last
    available close in [start_date, end_date]."""
    p = prices_df[prices_df["ticker"] == ticker].copy()
    p["date"] = pd.to_datetime(p["date"])
    p = p[(p["date"] >= pd.Timestamp(start_date)) & (p["date"] <= pd.Timestamp(end_date))].sort_values("date")
    if len(p) < 2:
        raise ValueError(f"not enough price observations for {ticker} in [{start_date}, {end_date}]")
    start_close = float(p["close"].iloc[0])
    end_close = float(p["close"].iloc[-1])
    if start_close == 0:
        raise ValueError("start price is zero, cannot compute return")
    return (end_close / start_close) - 1.0


@dataclass
class RandomTradeBenchmarkResult:
    seed: int
    ticker: str
    trade_probability: float
    n_days: int
    n_days_in_market: int
    cumulative_return: float


def random_trade_benchmark(
    prices_df: pd.DataFrame,
    ticker: str,
    start_date,
    end_date,
    seed: int,
    trade_probability: float = 0.5,
) -> RandomTradeBenchmarkResult:
    """Reproducible random-trading benchmark: on each trading day in
    [start_date, end_date], a coin flip (seeded by `seed`, probability
    `trade_probability`) decides whether the random strategy is "in the
    market" (earns that day's return) or flat (earns 0) for that day.
    Deterministic given (prices, ticker, dates, seed, trade_probability)
    -- the whole point is to have a fixed, reproducible noise-trader
    comparison, not a fresh random outcome every run.
    """
    p = prices_df[prices_df["ticker"] == ticker].copy()
    p["date"] = pd.to_datetime(p["date"])
    p = p[(p["date"] >= pd.Timestamp(start_date)) & (p["date"] <= pd.Timestamp(end_date))].sort_values("date")
    if len(p) < 2:
        raise ValueError(f"not enough price observations for {ticker} in [{start_date}, {end_date}]")

    closes = p["close"].astype(float).to_numpy()
    daily_returns = closes[1:] / closes[:-1] - 1.0

    rng = np.random.default_rng(seed)
    in_market = rng.random(len(daily_returns)) < trade_probability
    strategy_returns = np.where(in_market, daily_returns, 0.0)
    cumulative_return = float(np.prod(1.0 + strategy_returns) - 1.0)

    return RandomTradeBenchmarkResult(
        seed=seed,
        ticker=ticker,
        trade_probability=trade_probability,
        n_days=len(daily_returns),
        n_days_in_market=int(in_market.sum()),
        cumulative_return=cumulative_return,
    )


def compare_to_benchmarks(
    agent_return: float,
    no_trade_return: float,
    random_trade_return: float,
) -> dict[str, float]:
    """Simple excess-return comparison helper."""
    return {
        "agent_return": agent_return,
        "no_trade_return": no_trade_return,
        "random_trade_return": random_trade_return,
        "agent_vs_no_trade": agent_return - no_trade_return,
        "agent_vs_random_trade": agent_return - random_trade_return,
    }
