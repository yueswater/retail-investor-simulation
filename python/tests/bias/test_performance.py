"""
Unit tests for sinopac/bias/performance.py, using synthetic data only.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import performance as perf  # noqa: E402


def make_price_series(ticker: str, start: str, n_days: int, daily_growth: float) -> pd.DataFrame:
    dates = pd.bdate_range(start=start, periods=n_days)
    closes = [100.0 * ((1 + daily_growth) ** i) for i in range(n_days)]
    return pd.DataFrame({"date": dates, "ticker": ticker, "close": closes})


def test_annualized_return_known_answer():
    # Exactly doubles over 252 trading days -> ~100% annualized.
    equity = pd.Series(np.linspace(100, 200, 253))
    ar = perf.annualized_return(equity, trading_days_per_year=252)
    assert ar == pytest.approx(1.0, abs=1e-9)


def test_annualized_return_requires_two_points():
    with pytest.raises(ValueError):
        perf.annualized_return(pd.Series([100.0]))


def test_trade_frequency_known_answer():
    trades = pd.DataFrame({"agent_id": ["a"] * 10})
    freq = perf.trade_frequency(trades, start_date="2026-01-01", end_date="2026-12-31")
    assert freq.n_trades == 10
    assert freq.n_calendar_days == 365
    assert freq.trades_per_year == pytest.approx(10 / (365 / 365.25), rel=1e-6)


def test_cost_ratio_known_answer():
    trades = pd.DataFrame({
        "quantity": [100, 200],
        "price": [10.0, 5.0],
        "fee": [10.0, 10.0],
    })
    # notional = 100*10 + 200*5 = 1000 + 1000 = 2000; fees = 20 -> ratio = 0.01
    ratio = perf.cost_ratio(trades)
    assert ratio == pytest.approx(0.01)


def test_cost_ratio_defaults_fee_to_zero_when_column_missing():
    trades = pd.DataFrame({"quantity": [10], "price": [5.0]})
    assert perf.cost_ratio(trades) == pytest.approx(0.0)


def test_chasing_indicator_detects_buying_high_and_selling_low():
    prices = make_price_series("2330", "2026-01-01", n_days=40, daily_growth=0.01)
    dates = prices["date"].to_list()
    # Buy on a day well into the uptrend (pre-buy momentum should be positive).
    buy_date = dates[20]
    # Sell right after a drop we inject manually.
    prices.loc[prices["date"] == dates[25], "close"] = prices.loc[prices["date"] == dates[20], "close"].values[0] * 0.8
    prices.loc[prices["date"] == dates[26], "close"] = prices.loc[prices["date"] == dates[25], "close"].values[0]
    sell_date = dates[26]

    trades = pd.DataFrame({
        "agent_id": ["a1", "a1"],
        "date": [buy_date, sell_date],
        "ticker": ["2330", "2330"],
        "side": ["buy", "sell"],
        "quantity": [100, 100],
        "price": [1.0, 1.0],
    })
    ind = perf.chasing_indicator(trades, prices, lookback=5, horizon=5)
    assert ind.n_buys == 1
    assert ind.n_sells == 1
    assert ind.pre_buy_momentum > 0  # bought after a run-up
    assert ind.pre_sell_momentum < 0  # sold after a drop


def test_no_trade_benchmark_known_answer():
    prices = make_price_series("2330", "2026-01-01", n_days=10, daily_growth=0.0)
    prices.loc[prices.index[-1], "close"] = 110.0  # start=100, end=110
    r = perf.no_trade_benchmark(prices, "2330", prices["date"].min(), prices["date"].max())
    assert r == pytest.approx(0.10)


def test_no_trade_benchmark_raises_on_insufficient_data():
    prices = make_price_series("2330", "2026-01-01", n_days=1, daily_growth=0.0)
    with pytest.raises(ValueError):
        perf.no_trade_benchmark(prices, "2330", "2026-01-01", "2026-01-01")


def test_random_trade_benchmark_is_reproducible_with_same_seed():
    prices = make_price_series("2330", "2026-01-01", n_days=120, daily_growth=0.001)
    r1 = perf.random_trade_benchmark(prices, "2330", prices["date"].min(), prices["date"].max(), seed=2024)
    r2 = perf.random_trade_benchmark(prices, "2330", prices["date"].min(), prices["date"].max(), seed=2024)
    assert r1 == r2  # dataclasses compare by value


def test_random_trade_benchmark_differs_with_different_seed():
    prices = make_price_series("2330", "2026-01-01", n_days=120, daily_growth=0.001)
    r1 = perf.random_trade_benchmark(prices, "2330", prices["date"].min(), prices["date"].max(), seed=1)
    r2 = perf.random_trade_benchmark(prices, "2330", prices["date"].min(), prices["date"].max(), seed=2)
    assert r1.cumulative_return != r2.cumulative_return


def test_compare_to_benchmarks_known_answer():
    out = perf.compare_to_benchmarks(agent_return=0.10, no_trade_return=0.05, random_trade_return=0.02)
    assert out["agent_vs_no_trade"] == pytest.approx(0.05)
    assert out["agent_vs_random_trade"] == pytest.approx(0.08)
