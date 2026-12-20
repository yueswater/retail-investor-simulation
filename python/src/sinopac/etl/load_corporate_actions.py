#!/usr/bin/env python3
"""
load_corporate_actions.py

Adds one table, `corporate_actions`, to an EXISTING market SQLite database
(the file python/etl/load_market_sqlite.py builds). The bank server copies
this table into its own database at startup (c/apps/bank_server.c) and
src/corporate_actions.c applies the events to accounts during settlement.

This script is deliberately separate from load_market_sqlite.py: it only
drops and recreates `corporate_actions`, inside one transaction, and never
touches any other table in the file.

Exact representation of per-share amounts and ratios
----------------------------------------------------
The source columns are DECIMAL(24,12). A synthetic cash dividend could be
5.000012 TWD per share, and a capital-reduction ratio is 0.599999987654,
neither of which fits MONEY_SCALE (10^4). Every such column is therefore
stored as an INTEGER holding the decimal value times 10^12 (the column name
ends in `_e12`): 5.000012 -> 5000012000000. Because the source scale is
exactly 12, this is the decimal's own unscaled integer, so nothing is ever
rounded. Values are read from Parquet as Python Decimal objects (pyarrow
decimal128) and converted with Decimal.scaleb(12); they never pass through
binary floating point. A value that would not be an integer after scaling,
or that does not fit in a signed 64-bit integer, aborts the load.

Dates are stored as INTEGER YYYYMMDD like every other table the C side
reads. An empty (NULL) source field stays NULL; nothing is filled in.

cash_dividend and cash_dividend_per_share are documented as identical; the
script checks that they are and stores only cash_dividend_e12.

cash_amount_announced_at (when the final amount of a dividend that was
only indicative on the ex-date became public) is kept as text and also as
cash_amount_announced_date, its calendar date in Taipei time (UTC+8), so
the C side can keep the final amount from the agent until it was public.

Usage:
    python -m sinopac.etl.load_corporate_actions \
        --db path/to/market.sqlite \
        [--parquet data/normalized/corporate_actions.parquet]
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import sqlite3
import sys
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal
from pathlib import Path

import pyarrow.parquet as pq

DEFAULT_PARQUET = REPO_ROOT / "data" / "normalized" / "corporate_actions.parquet"
PER_SHARE_EXPONENT = 12  # stored integer = value * 10**12
INT64_MAX = 2**63 - 1
TAIPEI = timezone(timedelta(hours=8))

# Columns of the source table this script needs. Anything else (evidence,
# hashes) stays in the Parquet file.
DECIMAL_COLUMNS = {
    "cash_dividend": "cash_dividend_e12",
    "stock_dividend_ratio": "stock_dividend_ratio_e12",
    "share_exchange_ratio": "share_exchange_ratio_e12",
    "cash_return_per_share": "cash_return_per_share_e12",
    "indicative_cash_dividend": "indicative_cash_dividend_e12",
}
DATE_COLUMNS = ["ex_date", "announced_date", "payment_date", "share_delivery_date", "share_tradable_date"]

CREATE_TABLE_SQL = """
CREATE TABLE corporate_actions (
    event_id                     TEXT PRIMARY KEY,
    market                       TEXT NOT NULL,
    ticker                       TEXT NOT NULL,
    ex_date                      INTEGER NOT NULL,  -- YYYYMMDD
    action_type                  TEXT NOT NULL,
    cash_dividend_e12            INTEGER,           -- TWD per share x 10^12
    stock_dividend_ratio_e12     INTEGER,           -- new shares per old share x 10^12
    share_exchange_ratio_e12     INTEGER,           -- new shares per old share x 10^12
    cash_return_per_share_e12    INTEGER,           -- TWD per share x 10^12
    indicative_cash_dividend_e12 INTEGER,           -- TWD per share x 10^12
    cash_amount_announced_at     TEXT,
    cash_amount_announced_date   INTEGER,           -- YYYYMMDD, Taipei date of the line above
    payment_date                 INTEGER,
    share_delivery_date          INTEGER,
    share_tradable_date          INTEGER,
    target_market                TEXT,
    target_ticker                TEXT,
    announced_date               INTEGER,
    currency                     TEXT,
    quality_status               TEXT
)
"""
INSERT_COLUMNS = [
    "event_id", "market", "ticker", "ex_date", "action_type",
    "cash_dividend_e12", "stock_dividend_ratio_e12", "share_exchange_ratio_e12",
    "cash_return_per_share_e12", "indicative_cash_dividend_e12",
    "cash_amount_announced_at", "cash_amount_announced_date",
    "payment_date", "share_delivery_date", "share_tradable_date",
    "target_market", "target_ticker", "announced_date", "currency", "quality_status",
]


def decimal_to_e12(value, column: str, event_id: str) -> int | None:
    """Exact Decimal -> integer x 10^12. NULL stays None. Refuses floats so
    a schema change upstream cannot silently reintroduce binary rounding."""
    if value is None:
        return None
    if not isinstance(value, Decimal):
        raise ValueError(f"{event_id}: {column} is {type(value).__name__}, expected an exact decimal")
    scaled = value.scaleb(PER_SHARE_EXPONENT)
    if scaled != scaled.to_integral_value():
        raise ValueError(f"{event_id}: {column}={value} has more than {PER_SHARE_EXPONENT} decimals")
    as_int = int(scaled)
    if abs(as_int) > INT64_MAX:
        raise ValueError(f"{event_id}: {column}={value} does not fit a 64-bit integer at 10^12")
    return as_int


def date_to_yyyymmdd(value) -> int | None:
    if value is None:
        return None
    if isinstance(value, datetime):
        value = value.date()
    if not isinstance(value, date):
        raise ValueError(f"expected a date, got {value!r}")
    return value.year * 10000 + value.month * 100 + value.day


def taipei_date_of(timestamp_text: str | None) -> int | None:
    """Calendar date in Taipei of an ISO-8601 timestamp with an offset. A
    timestamp without an offset is refused rather than guessed."""
    if timestamp_text is None:
        return None
    parsed = datetime.fromisoformat(timestamp_text)
    if parsed.tzinfo is None:
        raise ValueError(f"timestamp without a time zone: {timestamp_text!r}")
    return date_to_yyyymmdd(parsed.astimezone(TAIPEI).date())


def convert_row(row: dict) -> tuple:
    event_id = row["event_id"]
    if not event_id:
        raise ValueError("row without event_id")
    if row.get("cash_dividend") != row.get("cash_dividend_per_share"):
        raise ValueError(f"{event_id}: cash_dividend and cash_dividend_per_share differ")
    out = {
        "event_id": event_id,
        "market": row["market"],
        "ticker": row["ticker"],
        "action_type": row["action_type"],
        "cash_amount_announced_at": row.get("cash_amount_announced_at"),
        "cash_amount_announced_date": taipei_date_of(row.get("cash_amount_announced_at")),
        "target_market": row.get("target_market"),
        "target_ticker": row.get("target_ticker"),
        "currency": row.get("currency"),
        "quality_status": row.get("quality_status"),
    }
    for src, dst in DECIMAL_COLUMNS.items():
        out[dst] = decimal_to_e12(row.get(src), src, event_id)
    for col in DATE_COLUMNS:
        out[col] = date_to_yyyymmdd(row.get(col))
    if out["ex_date"] is None or not out["market"] or not out["ticker"] or not out["action_type"]:
        raise ValueError(f"{event_id}: market, ticker, ex_date and action_type are required")
    return tuple(out[c] for c in INSERT_COLUMNS)


def read_parquet_rows(parquet_path: Path) -> list[tuple]:
    table = pq.read_table(parquet_path)
    return [convert_row(row) for row in table.to_pylist()]


def replace_table(db_path: Path, records: list[tuple]) -> None:
    """Drops and recreates corporate_actions in one transaction. Other
    tables are not read or written."""
    conn = sqlite3.connect(str(db_path), isolation_level=None)
    try:
        conn.execute("BEGIN IMMEDIATE")
        try:
            conn.execute("DROP TABLE IF EXISTS corporate_actions")
            conn.execute(CREATE_TABLE_SQL)
            conn.execute("CREATE INDEX idx_corporate_actions_ex_date ON corporate_actions(ex_date)")
            placeholders = ",".join("?" for _ in INSERT_COLUMNS)
            conn.executemany(
                f"INSERT INTO corporate_actions ({','.join(INSERT_COLUMNS)}) VALUES ({placeholders})",
                records,
            )
            conn.execute("COMMIT")
        except BaseException:
            conn.execute("ROLLBACK")
            raise
    finally:
        conn.close()


def load(db_path: Path, parquet_path: Path) -> int:
    if not db_path.is_file():
        raise FileNotFoundError(f"{db_path} does not exist; build it with load_market_sqlite.py first")
    records = read_parquet_rows(parquet_path)
    replace_table(db_path, records)
    return len(records)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--db", required=True, help="existing market SQLite file to add the table to")
    parser.add_argument("--parquet", default=str(DEFAULT_PARQUET))
    args = parser.parse_args()
    try:
        n = load(Path(args.db), Path(args.parquet))
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    print(f"wrote corporate_actions ({n} rows) into {args.db}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
