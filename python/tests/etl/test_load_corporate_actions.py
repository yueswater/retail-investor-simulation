"""
Tests for python/etl/load_corporate_actions.py.

A tiny synthetic Parquet file checks the exact integer representation
(10^12 scale, no binary floating point), that an existing corporate_actions
table is replaced and that every other table is left untouched. One test
loads the real data/normalized/corporate_actions.parquet into a scratch
database and compares row counts per action type (skipped if the file is
absent).
"""
from __future__ import annotations

import sqlite3
import sys
from collections import Counter
from datetime import date
from decimal import Decimal
from pathlib import Path

from sinopac.paths import REPO_ROOT
import pyarrow as pa
import pyarrow.parquet as pq
import pytest


from sinopac.etl import load_corporate_actions as lca  # noqa: E402

REAL_PARQUET = REPO_ROOT / "data" / "normalized" / "corporate_actions.parquet"
DEC = pa.decimal128(24, 12)


def write_synthetic_parquet(path: Path, rows: list[dict]) -> None:
    schema = pa.schema(
        [
            ("market", pa.string()),
            ("ticker", pa.string()),
            ("ex_date", pa.date32()),
            ("action_type", pa.string()),
            ("announced_date", pa.date32()),
            ("cash_dividend", DEC),
            ("cash_dividend_per_share", DEC),
            ("stock_dividend_ratio", DEC),
            ("payment_date", pa.date32()),
            ("share_exchange_ratio", DEC),
            ("cash_return_per_share", DEC),
            ("share_delivery_date", pa.date32()),
            ("share_tradable_date", pa.date32()),
            ("target_market", pa.string()),
            ("target_ticker", pa.string()),
            ("indicative_cash_dividend", DEC),
            ("cash_amount_announced_at", pa.string()),
            ("currency", pa.string()),
            ("event_id", pa.string()),
            ("quality_status", pa.string()),
        ]
    )
    full_rows = [{name: row.get(name) for name in schema.names} for row in rows]
    pq.write_table(pa.Table.from_pylist(full_rows, schema=schema), path)


SYNTHETIC_ROWS = [
    {
        "market": "TWSE", "ticker": "2330", "ex_date": date(2025, 12, 11), "action_type": "cash_dividend",
        "cash_dividend": Decimal("5.000012"), "cash_dividend_per_share": Decimal("5.000012"),
        "stock_dividend_ratio": Decimal("0"), "payment_date": date(2026, 1, 8), "currency": "NTD",
        "event_id": "e-cash", "quality_status": "usable_partial_evidence",
    },
    {
        "market": "TPEX", "ticker": "3593", "ex_date": date(2025, 12, 22), "action_type": "capital_reduction",
        "share_exchange_ratio": Decimal("0.599999987654"), "cash_return_per_share": Decimal("0"),
        "event_id": "e-reduce",
    },
    {
        "market": "TPEX", "ticker": "8183", "ex_date": date(2026, 10, 1), "action_type": "share_conversion",
        "share_exchange_ratio": Decimal("0.342"), "target_market": "TWSE", "target_ticker": "6191",
        "event_id": "e-convert",
    },
    {
        "market": "TWSE", "ticker": "9998", "ex_date": date(2026, 7, 15), "action_type": "cash_dividend",
        "cash_dividend": Decimal("15.456789610000"), "cash_dividend_per_share": Decimal("15.456789610000"),
        "indicative_cash_dividend": Decimal("15.123456"),
        "cash_amount_announced_at": "2026-07-29T16:28:53+08:00", "event_id": "e-indicative",
    },
    {
        "market": "TWSE", "ticker": "5519", "ex_date": date(2026, 7, 10), "action_type": "cash_and_stock_dividend",
        "event_id": "e-empty",
    },
]


def make_market_db(path: Path) -> None:
    conn = sqlite3.connect(str(path))
    conn.executescript(
        """
        CREATE TABLE market_daily_bars (ticker TEXT, market TEXT, trade_date INTEGER, vwap INTEGER);
        INSERT INTO market_daily_bars VALUES ('2330', 'TWSE', 20251211, 10000000);
        CREATE TABLE market_sqlite_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
        INSERT INTO market_sqlite_meta VALUES ('start', '2025-11-26');
        CREATE TABLE corporate_actions (stale INTEGER);
        INSERT INTO corporate_actions VALUES (1), (2), (3), (4), (5), (6), (7);
        """
    )
    conn.commit()
    conn.close()


def table_dump(conn: sqlite3.Connection, name: str) -> list[tuple]:
    return conn.execute(f"SELECT * FROM {name} ORDER BY 1").fetchall()


def test_exact_integer_representation_and_replacement(tmp_path: Path) -> None:
    parquet = tmp_path / "ca.parquet"
    db = tmp_path / "market.sqlite"
    write_synthetic_parquet(parquet, SYNTHETIC_ROWS)
    make_market_db(db)

    conn = sqlite3.connect(str(db))
    bars_before = table_dump(conn, "market_daily_bars")
    meta_before = table_dump(conn, "market_sqlite_meta")
    conn.close()

    assert lca.load(db, parquet) == len(SYNTHETIC_ROWS)

    conn = sqlite3.connect(str(db))
    try:
        # Other tables untouched.
        assert table_dump(conn, "market_daily_bars") == bars_before
        assert table_dump(conn, "market_sqlite_meta") == meta_before
        # The stale table is gone, replaced by the new layout.
        cols = [r[1] for r in conn.execute("PRAGMA table_info(corporate_actions)")]
        assert "stale" not in cols and "cash_dividend_e12" in cols
        assert conn.execute("SELECT COUNT(*) FROM corporate_actions").fetchone()[0] == len(SYNTHETIC_ROWS)

        row = conn.execute(
            "SELECT cash_dividend_e12, typeof(cash_dividend_e12), stock_dividend_ratio_e12, ex_date, payment_date, "
            "currency FROM corporate_actions WHERE event_id='e-cash'"
        ).fetchone()
        assert row == (5000012000000, "integer", 0, 20251211, 20260108, "NTD")

        row = conn.execute(
            "SELECT share_exchange_ratio_e12, cash_return_per_share_e12, cash_dividend_e12, payment_date "
            "FROM corporate_actions WHERE event_id='e-reduce'"
        ).fetchone()
        assert row == (599999987654, 0, None, None)

        row = conn.execute(
            "SELECT share_exchange_ratio_e12, target_market, target_ticker FROM corporate_actions "
            "WHERE event_id='e-convert'"
        ).fetchone()
        assert row == (342000000000, "TWSE", "6191")

        row = conn.execute(
            "SELECT cash_dividend_e12, indicative_cash_dividend_e12, cash_amount_announced_date "
            "FROM corporate_actions WHERE event_id='e-indicative'"
        ).fetchone()
        assert row == (15456789610000, 15123456000000, 20260729)

        # Empty fields stay NULL, never 0.
        row = conn.execute(
            "SELECT cash_dividend_e12, stock_dividend_ratio_e12, payment_date FROM corporate_actions "
            "WHERE event_id='e-empty'"
        ).fetchone()
        assert row == (None, None, None)
        # No REAL anywhere.
        n_real = conn.execute(
            "SELECT COUNT(*) FROM corporate_actions WHERE typeof(cash_dividend_e12)='real' "
            "OR typeof(stock_dividend_ratio_e12)='real' OR typeof(share_exchange_ratio_e12)='real' "
            "OR typeof(cash_return_per_share_e12)='real'"
        ).fetchone()[0]
        assert n_real == 0
    finally:
        conn.close()

    # Running again replaces the table instead of appending.
    assert lca.load(db, parquet) == len(SYNTHETIC_ROWS)
    conn = sqlite3.connect(str(db))
    assert conn.execute("SELECT COUNT(*) FROM corporate_actions").fetchone()[0] == len(SYNTHETIC_ROWS)
    conn.close()


def test_missing_database_is_refused(tmp_path: Path) -> None:
    parquet = tmp_path / "ca.parquet"
    write_synthetic_parquet(parquet, SYNTHETIC_ROWS)
    with pytest.raises(FileNotFoundError):
        lca.load(tmp_path / "absent.sqlite", parquet)
    assert not (tmp_path / "absent.sqlite").exists()


def test_float_input_is_refused() -> None:
    with pytest.raises(ValueError):
        lca.decimal_to_e12(5.000012, "cash_dividend", "e")
    assert lca.decimal_to_e12(Decimal("5.000012"), "cash_dividend", "e") == 5000012000000
    with pytest.raises(ValueError):
        lca.decimal_to_e12(Decimal("0.0000000000001"), "cash_dividend", "e")


def test_bad_row_leaves_existing_table_alone(tmp_path: Path) -> None:
    parquet = tmp_path / "ca.parquet"
    db = tmp_path / "market.sqlite"
    make_market_db(db)
    bad = dict(SYNTHETIC_ROWS[0])
    bad["cash_dividend_per_share"] = Decimal("5.1")  # disagrees with cash_dividend
    write_synthetic_parquet(parquet, [bad])
    with pytest.raises(ValueError):
        lca.load(db, parquet)
    conn = sqlite3.connect(str(db))
    assert conn.execute("SELECT COUNT(*) FROM corporate_actions").fetchone()[0] == 7  # stale table kept
    conn.close()


@pytest.mark.skipif(not REAL_PARQUET.is_file(), reason="real corporate_actions.parquet not present")
def test_real_data_row_counts(tmp_path: Path) -> None:
    db = tmp_path / "market.sqlite"
    sqlite3.connect(str(db)).close()
    n = lca.load(db, REAL_PARQUET)

    source = pq.read_table(REAL_PARQUET, columns=["action_type", "cash_dividend"]).to_pylist()
    expected = Counter(r["action_type"] for r in source)
    assert n == len(source)

    conn = sqlite3.connect(str(db))
    try:
        got = dict(conn.execute("SELECT action_type, COUNT(*) FROM corporate_actions GROUP BY action_type"))
        assert got == dict(expected)
        # Same number of non-empty cash amounts as the source.
        n_cash = conn.execute("SELECT COUNT(cash_dividend_e12) FROM corporate_actions").fetchone()[0]
        assert n_cash == sum(1 for r in source if r["cash_dividend"] is not None)
    finally:
        conn.close()
