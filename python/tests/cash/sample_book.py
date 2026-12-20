"""Deterministic cash paths for offline tests, without vendor quotes."""

from types import SimpleNamespace

import numpy as np
import pandas as pd

from sinopac.cash.idle_cash import Book, ROOT, UNIT

RECORDS = ROOT / "data/run_records"
TEJ = ROOT / "data/metadata/tej"
HAS_BOOK = all(
    path.is_file()
    for path in (
        TEJ / "etf_0050_daily.parquet",
        TEJ / "etf_0050_cash_dividends.parquet",
        *(RECORDS / f"cli_{m}_high_daily_accounts.parquet" for m in ("sol", "terra")),
        *(RECORDS / f"cli_{m}_high/trades.csv" for m in ("sol", "terra")),
    )
)


def sample_book():
    if HAS_BOOK:
        return Book()
    rng = np.random.default_rng(37)
    days = pd.bdate_range("2001-01-01", periods=242)
    ids = np.array([f"{m}/retail-{i:02}" for m in ("sol", "terra") for i in range(1, 21)])
    shape = (len(days), len(ids))
    initial = rng.integers(150_000, 500_000, len(ids)) * UNIT
    cash = (initial * rng.uniform(0.15, 0.9, shape)).astype("int64")
    nav = initial + rng.integers(-10_000, 10_000, shape) * UNIT
    cash[0] = nav[0] = initial
    price = rng.integers(70, 110, len(days)) * UNIT
    return SimpleNamespace(
        days=days, ids=ids, initial=initial, cash=cash, nav=nav,
        price=price, close=price + UNIT, original_fees=np.zeros_like(initial),
        div=[(days[75], days[90], UNIT)],
    )
