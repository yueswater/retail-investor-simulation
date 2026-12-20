"""
Tests for the warm-up handling in python/etl/load_market_sqlite.py, on tiny
synthetic Parquet files written to tmp_path (no real market data needed).
"""
from __future__ import annotations

import datetime as dt
import sqlite3
import sys
from decimal import Decimal
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest


from sinopac.etl import load_market_sqlite as lm  # noqa: E402

D = dt.date.fromisoformat
P = pa.decimal128(18, 4)
START, END, WARMUP_START = "2025-11-26", "2025-11-28", "2025-11-20"


def dec(x):
    return None if x is None else Decimal(str(x)).quantize(Decimal(".0001"))


def write(path: Path, rows: list[dict], schema: pa.Schema) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(pa.Table.from_pylist(rows, schema=schema), path)


PRICE_SCHEMA = pa.schema([("date", pa.date32()), ("market", pa.string()), ("ticker", pa.string()),
                          ("open", P), ("high", P), ("low", P), ("close", P), ("volume_shares", pa.int64()),
                          ("turnover_twd", pa.int64()), ("vwap", P), ("source_file", pa.string()),
                          ("source_table", pa.int64()), ("source_row", pa.int64())])
STATUS_SCHEMA = pa.schema([("date", pa.date32()), ("market", pa.string()), ("ticker", pa.string()),
                           ("is_listed", pa.bool_()), ("can_buy", pa.bool_()), ("can_sell", pa.bool_()),
                           ("can_buy_baseline", pa.bool_()), ("can_sell_baseline", pa.bool_())])
CAL_SCHEMA = pa.schema([("market", pa.string()), ("date", pa.date32()), ("is_trading_day", pa.bool_()),
                        ("session_close_at", pa.string()), ("source_file", pa.string()),
                        ("validation_status", pa.string())])
IDX_SCHEMA = pa.schema([("index_code", pa.string()), ("market", pa.string()), ("date", pa.date32()),
                        ("open", P), ("high", P), ("low", P), ("close", P), ("published_at", pa.string()),
                        ("source_file", pa.string()), ("source_row", pa.int64()),
                        ("price_validation_status", pa.string()), ("publication_time_status", pa.string()),
                        ("point_in_time_ready", pa.bool_())])
SEC_SCHEMA = pa.schema([("ticker", pa.string()), ("market", pa.string()), ("name", pa.string()),
                        ("valid_from", pa.date32()), ("valid_to", pa.date32())])


def price_row(date, ticker, close, volume=1000):
    c = dec(close)
    return {"date": D(date), "market": "TWSE", "ticker": ticker, "open": c, "high": c, "low": c, "close": c,
            "volume_shares": volume, "turnover_twd": int(volume * close) if close else 0,
            "vwap": c if volume else None, "source_file": "s", "source_table": 0, "source_row": 1}


def cal_rows(dates_states):
    return [{"market": "TWSE", "date": D(d), "is_trading_day": s, "session_close_at": None, "source_file": "s",
             "validation_status": "v"} for d, s in dates_states]


def idx_row(date, code, market, close):
    return {"index_code": code, "market": market, "date": D(date), "open": None, "high": None, "low": None,
            "close": dec(close), "published_at": None, "source_file": "s", "source_row": 1,
            "price_validation_status": "passed_available_price_checks",
            "publication_time_status": "missing_not_verified", "point_in_time_ready": False}


@pytest.fixture
def dirs(tmp_path):
    norm = tmp_path / "normalized"
    bt_days = ["2025-11-26", "2025-11-27", "2025-11-28"]
    write(norm / "daily_prices.parquet",
          [price_row(d, "2330", 1400 + i) for i, d in enumerate(bt_days)] + [price_row("2025-11-27", "6589", 50)],
          PRICE_SCHEMA)
    write(norm / "trading_status.parquet",
          [{"date": D(d), "market": "TWSE", "ticker": t, "is_listed": True, "can_buy": None, "can_sell": None,
            "can_buy_baseline": True, "can_sell_baseline": True}
           for d in bt_days for t in ["2330", "6589"]], STATUS_SCHEMA)
    write(norm / "trading_calendar.parquet", cal_rows([(d, True) for d in bt_days]), CAL_SCHEMA)
    write(norm / "market_indices.parquet",
          [idx_row(d, "TWSE:TAIEX", "TWSE", 27000) for d in bt_days] + [idx_row("2025-11-26", "^GSPC", "US", 6800)],
          IDX_SCHEMA)
    write(norm / "securities.parquet",
          [{"ticker": "2330", "market": "TWSE", "name": "TSMC", "valid_from": D("2025-11-26"),
            "valid_to": D("2025-11-29")}], SEC_SCHEMA)
    return {"norm": norm, "warm": tmp_path / "warm", "out": tmp_path / "out"}


def write_warmup(warm: Path, with_calendar: bool = True):
    write(warm / lm.WARMUP_PRICES_NAME,
          [price_row("2025-11-19", "2330", 1300),           # before warmup_start: ignored
           price_row("2025-11-20", "2330", 1350),
           price_row("2025-11-21", "2330", 1360),
           price_row("2025-11-24", "2330", None, volume=0),  # no trade: NULL stays NULL
           price_row("2025-11-25", "6589", 45),
           price_row("2025-11-26", "2330", 9999)],          # on/after start: ignored
          PRICE_SCHEMA)
    write(warm / lm.WARMUP_INDICES_NAME,
          [idx_row("2025-11-21", "TWSE:TAIEX", "TWSE", 26000), idx_row("2025-11-25", "^GSPC", "US", 6700),
           idx_row("2025-11-26", "TWSE:TAIEX", "TWSE", 1)], IDX_SCHEMA)
    if with_calendar:
        write(warm / lm.WARMUP_CALENDAR_NAME,
              cal_rows([("2025-11-20", True), ("2025-11-21", True), ("2025-11-22", False), ("2025-11-23", False),
                        ("2025-11-24", True), ("2025-11-25", True)]), CAL_SCHEMA)


def run(dirs, name, *extra):
    out = dirs["out"] / name
    rc = lm.main(["--out", str(out), "--start", START, "--end", END, "--warmup-start", WARMUP_START,
                  "--eligibility-mode", "baseline", "--normalized-dir", str(dirs["norm"]),
                  "--warmup-dir", str(dirs["warm"]), *extra])
    assert rc == 0
    return out


def tables(path: Path) -> dict[str, list]:
    c = sqlite3.connect(path)
    try:
        names = [n for (n,) in c.execute("SELECT name FROM sqlite_master WHERE type='table' ORDER BY name")]
        out = {n: sorted(c.execute(f"SELECT * FROM {n}").fetchall(), key=repr) for n in names}
        out["__schema__"] = sorted(c.execute("SELECT type, name, sql FROM sqlite_master").fetchall(), key=repr)
    finally:
        c.close()
    out["market_sqlite_meta"] = [r for r in out["market_sqlite_meta"] if r[0] != "generated_at_utc"]
    return out


def meta(path: Path) -> dict[str, str]:
    c = sqlite3.connect(path)
    try:
        return dict(c.execute("SELECT key, value FROM market_sqlite_meta"))
    finally:
        c.close()


def query(path: Path, sql: str, params=()):
    c = sqlite3.connect(path)
    try:
        return c.execute(sql, params).fetchall()
    finally:
        c.close()


def test_without_warmup_files(dirs):
    out = run(dirs, "a.sqlite")
    m = meta(out)
    assert m["start"] == START and m["warmup_start"] == START
    assert "num_warmup_market_daily_bars" not in m
    assert query(out, "SELECT MIN(trade_date) FROM market_daily_bars")[0][0] == 20251126
    assert query(out, "SELECT MIN(trade_date) FROM trading_calendar")[0][0] == 20251126


def test_with_warmup_files(dirs):
    write_warmup(dirs["warm"])
    out = run(dirs, "w.sqlite")

    warm_bars = query(out, "SELECT ticker, trade_date, close, vwap, is_suspended, is_delisted FROM market_daily_bars "
                           "WHERE trade_date < 20251126 ORDER BY ticker, trade_date")
    assert warm_bars == [("2330", 20251120, 13500000, 13500000, 1, 0),
                         ("2330", 20251121, 13600000, 13600000, 1, 0),
                         ("2330", 20251124, None, None, 1, 0),
                         ("6589", 20251125, 450000, 450000, 1, 0)]
    # Delivered rows keep their own flags and values; the warm-up row dated on start was ignored.
    assert query(out, "SELECT close, is_suspended FROM market_daily_bars WHERE ticker='2330' AND trade_date=20251126") \
        == [(14000000, 0)]

    # tradable_universe describes the tradable period only.
    assert query(out, "SELECT ticker, effective_from, effective_to FROM tradable_universe ORDER BY ticker") \
        == [("2330", 20251126, 20251128), ("6589", 20251127, 20251127)]

    assert query(out, "SELECT trade_date, is_trading_day FROM trading_calendar WHERE trade_date < 20251126 "
                      "ORDER BY trade_date") == [(20251120, 1), (20251121, 1), (20251122, 0), (20251123, 0),
                                                 (20251124, 1), (20251125, 1)]
    assert query(out, "SELECT index_code, trade_date, close FROM market_indices WHERE trade_date < 20251126 "
                      "ORDER BY index_code") == [("TWSE:TAIEX", 20251121, 260000000), ("^GSPC", 20251125, 67000000)]
    assert query(out, "SELECT close FROM market_indices WHERE index_code='TWSE:TAIEX' AND trade_date=20251126") \
        == [(270000000,)]

    m = meta(out)
    assert m["start"] == START and m["warmup_start"] == "2025-11-20"
    assert m["num_warmup_market_daily_bars"] == "4" and m["num_warmup_trading_calendar_rows"] == "6"
    assert m["num_warmup_market_indices_rows"] == "2" and m["num_market_daily_bars"] == "8"


def test_warmup_leaves_delivered_period_unchanged(dirs):
    plain = tables(run(dirs, "plain.sqlite"))
    write_warmup(dirs["warm"])
    warm = tables(run(dirs, "warm.sqlite"))
    assert warm["tradable_universe"] == plain["tradable_universe"]
    assert warm["securities"] == plain["securities"]
    for t in ["market_daily_bars", "trading_calendar", "market_indices"]:
        col = 2 if t != "trading_calendar" else 1
        assert [r for r in warm[t] if r[col] >= 20251126] == plain[t], t


def test_no_warmup_flag_reproduces_database_without_warmup_files(dirs):
    plain = tables(run(dirs, "plain.sqlite"))
    write_warmup(dirs["warm"])
    flagged = tables(run(dirs, "flagged.sqlite", "--no-warmup"))
    assert flagged == plain


def test_calendar_falls_back_to_warmup_bars(dirs):
    write_warmup(dirs["warm"], with_calendar=False)
    out = run(dirs, "fallback.sqlite")
    assert query(out, "SELECT market, trade_date, is_trading_day FROM trading_calendar WHERE trade_date < 20251126 "
                      "ORDER BY trade_date") == [("TWSE", 20251120, 1), ("TWSE", 20251121, 1), ("TWSE", 20251124, 1),
                                                 ("TWSE", 20251125, 1)]
    assert "dates with bars" in meta(out)["warmup_source"]


def test_tables_the_loader_does_not_own_survive(dirs):
    out = dirs["out"] / "shared.sqlite"
    out.parent.mkdir(parents=True, exist_ok=True)
    c = sqlite3.connect(out)
    c.execute("CREATE TABLE corporate_actions (event_id TEXT PRIMARY KEY, ticker TEXT)")
    c.execute("INSERT INTO corporate_actions VALUES ('e1', '2330')")
    c.commit()
    c.close()
    write_warmup(dirs["warm"])
    run(dirs, "shared.sqlite")
    assert query(out, "SELECT * FROM corporate_actions") == [("e1", "2330")]
