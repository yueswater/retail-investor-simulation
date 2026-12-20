#!/usr/bin/env python3
"""
load_market_sqlite.py

Phase 5 ETL: converts the Phase 1 normalized parquet market data
(data/normalized/*.parquet) into a plain SQLite database
(default: data/market.sqlite) that the C banking core (src/market.c and
friends) can query directly -- the C side has no parquet reader, so this is
the one and only bridge between the Python data pipeline and the C runtime.

Why this matters for correctness (please read before changing rounding):
  - Prices/VWAP are stored as INTEGER, scaled by MONEY_SCALE (10000), exactly
    matching include/money.h. We NEVER store money/price as SQLite REAL.
    Scaling is done via Decimal(str(float_value)) rather than
    float_value * 10000 directly, specifically to avoid binary-float noise
    being baked into the persisted integer (e.g. 21.95 * 10000 can land on
    219499.99999994 in binary float; going through the decimal string
    representation first avoids that class of bug).
  - trading_status.can_buy / can_sell (the "official" columns) are NEVER
    True in this data delivery (see data/metadata/quality_report_events.json,
    discovered in Phase 1) -- only can_buy_baseline / can_sell_baseline carry
    real signal. config/market.yaml's tradable_eligibility_mode controls
    which pair this script copies into market_daily_bars.is_suspended:
      baseline -> derived from can_buy_baseline/can_sell_baseline (the only
                  mode that lets the backtest actually execute any trade)
      strict   -> derived from the official can_buy/can_sell columns, which
                  will make is_suspended=1 for virtually every row. This is
                  intentional/expected (not a bug) -- it demonstrates why
                  "strict" mode is unusable with this data delivery, exactly
                  as config/market.yaml's comment says.
  - market_indices: published_at is NULL and point_in_time_ready is False
    for EVERY index row in this delivery, so the point-in-time rule is
    enforced by the READER (src/snapshot_builder.c), not by this script:
      * TWSE/TPEX index rows dated T are closing values of Taiwan trading
        day T. The agent decides after T's close, so rows with
        trade_date <= T are safe.
      * US index rows dated D are closing values of the US session on
        calendar date D, which ends around 04:00-05:00 Taipei time on D+1.
        A US row dated the SAME calendar day as Taiwan trading day T is
        therefore still in the future at decision time. The reader only
        uses US rows with trade_date < T (strictly earlier calendar date),
        which had all closed before Taiwan's session T even opened.
    This script imports all three markets and leaves that filtering to the
    reader. Any new reader of market_indices MUST apply the same rule.
  - securities: company names, used only to label tickers in the agent's
    daily snapshot. A ticker can have more than one row (name changes);
    valid_to is exclusive, matching the source table.

Warm-up history (price history the agent sees but never trades in):
  The delivered tables start exactly on backtest_start, so without help the
  agent's 20/60-day lookbacks are "n/a" for the first weeks. When
  python/etl/build_warmup_prices.py has written
      data/raw/market-data/warmup_daily_prices.parquet
      data/raw/market-data/warmup_market_indices.parquet
      data/raw/market-data/warmup_trading_calendar.parquet
  this script also loads their rows with warmup_start <= date < --start into
  the SAME tables as the delivered rows. The rules that keep the warm-up
  from leaking into trading:
    * warm-up rows in market_daily_bars always have is_suspended = 1, so
      even an order that somehow reached the broker before --start could
      not fill. (No order is ever placed before --start.)
    * tradable_universe is computed from the delivered rows only; its
      effective_from never moves back into the warm-up.
    * market_sqlite_meta 'start' stays the first backtest day; the C runner
      uses it to know where trading begins. 'warmup_start' is the first
      warm-up day actually loaded (equal to 'start' without warm-up data).
  Warm-up calendar rows come from warmup_trading_calendar.parquet (official
  holiday schedules cross-checked with observed index rows, built the same
  way as the delivered calendar). If that file is missing but warm-up bars
  exist, the calendar is derived from the bars: a (market, date) with bars
  is a trading day; other days get no row. --no-warmup skips all of this
  and reproduces the pre-warm-up database (only 'warmup_start' = 'start' is
  added to market_sqlite_meta). The warm-up files are read directly, not
  through data/normalized/, because validate_prices.py only removes exact
  duplicate rows and the builder already guarantees unique keys.

Tables this script owns are dropped and recreated (see build_schema());
any other table already in --out (for example the one
load_corporate_actions.py adds) is left untouched.

Usage:
    python -m sinopac.etl.load_market_sqlite \
        [--out data/market.sqlite] [--start 2025-11-26] [--end 2026-11-26] \
        [--warmup-start 2025-01-02] [--no-warmup]

With no arguments, --start/--end/--warmup-start default to
backtest_start/backtest_end/warmup_start read out of config/market.yaml (a
tiny ad-hoc line parser is used -- see read_market_yaml_dates() below --
since this project deliberately has no YAML parser dependency anywhere; this
is not a general YAML reader and must never be mistaken for one).
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import math
import re
import sqlite3
import sys
from datetime import datetime, timezone
from decimal import ROUND_HALF_UP, Decimal
from pathlib import Path

import duckdb

NORMALIZED_DIR = REPO_ROOT / "data" / "normalized"
WARMUP_DIR = REPO_ROOT / "data" / "raw" / "market-data"
WARMUP_PRICES_NAME = "warmup_daily_prices.parquet"
WARMUP_INDICES_NAME = "warmup_market_indices.parquet"
WARMUP_CALENDAR_NAME = "warmup_trading_calendar.parquet"
MARKET_YAML_PATH = REPO_ROOT / "config" / "market.yaml"
MONEY_SCALE = 10000


def read_market_yaml_dates() -> tuple[str, str, str]:
    """Pulls backtest_start / backtest_end / tradable_eligibility_mode out of
    config/market.yaml with a couple of regexes. Not a YAML parser -- see
    module docstring. Falls back to the known Phase 5 defaults if the file
    is missing or a key can't be found, so this script is still runnable
    standalone."""
    start, end, mode = "2025-11-26", "2026-11-26", "baseline"
    try:
        text = MARKET_YAML_PATH.read_text(encoding="utf-8")
    except OSError:
        return start, end, mode
    m = re.search(r"^backtest_start:\s*(\S+)", text, re.MULTILINE)
    if m:
        start = m.group(1)
    m = re.search(r"^backtest_end:\s*(\S+)", text, re.MULTILINE)
    if m:
        end = m.group(1)
    m = re.search(r"^tradable_eligibility_mode:\s*(\S+)", text, re.MULTILINE)
    if m:
        mode = m.group(1)
    return start, end, mode


def read_market_yaml_warmup_start(default: str = "2025-01-02") -> str:
    """warmup_start from config/market.yaml, same regex approach as above."""
    try:
        text = MARKET_YAML_PATH.read_text(encoding="utf-8")
    except OSError:
        return default
    m = re.search(r"^warmup_start:\s*(\S+)", text, re.MULTILINE)
    return m.group(1) if m else default


def to_yyyymmdd(date_str_or_obj) -> int:
    if hasattr(date_str_or_obj, "strftime"):
        return int(date_str_or_obj.strftime("%Y%m%d"))
    return int(str(date_str_or_obj).replace("-", "")[:8])


def scale_price(value) -> int | None:
    """Converts a float price into an integer scaled by MONEY_SCALE, going
    through a Decimal(str(...)) round-trip so the common case (a price with
    <=4 decimal digits, as all TW market prices have) is scaled exactly,
    instead of inheriting binary-float rounding noise. None/NaN -> None
    (SQL NULL), matching market_daily_bars.vwap's "NULL = no valid VWAP"
    convention in sql/banking_schema.sql."""
    if value is None:
        return None
    try:
        if isinstance(value, float) and math.isnan(value):
            return None
    except TypeError:
        pass
    d = Decimal(str(value)) * MONEY_SCALE
    return int(d.quantize(Decimal("1"), rounding=ROUND_HALF_UP))


def build_schema(conn: sqlite3.Connection) -> None:
    """Creates the tables this script owns. market_daily_bars and
    tradable_universe intentionally use the EXACT same column names/types as
    sql/banking_schema.sql so that src/market.c (which only knows how to
    query those two tables) can be pointed at this database directly, or
    this file's rows can be merged into the bank's own working database.
    See c/apps/backtest_runner.c's top-of-file comment for how the two
    databases are actually wired together at runtime.

    trading_calendar is a NEW table (not part of sql/banking_schema.sql) --
    it exists purely so backtest_runner can iterate "is this a trading day"
    without needing a YAML/date library in C.

    market_indices and securities are also NEW. They are read only by
    src/snapshot_builder.c when it renders the agent's daily snapshot; see
    the module docstring for the point-in-time rule on market_indices.
    """
    conn.executescript(
        """
        DROP TABLE IF EXISTS market_daily_bars;
        DROP TABLE IF EXISTS tradable_universe;
        DROP TABLE IF EXISTS trading_calendar;
        DROP TABLE IF EXISTS market_indices;
        DROP TABLE IF EXISTS securities;
        DROP TABLE IF EXISTS market_sqlite_meta;

        CREATE TABLE market_daily_bars (
            ticker          TEXT NOT NULL,
            market          TEXT NOT NULL,
            trade_date      INTEGER NOT NULL,
            open            INTEGER,
            high            INTEGER,
            low             INTEGER,
            close           INTEGER,
            volume          INTEGER,
            vwap            INTEGER,
            is_suspended    INTEGER NOT NULL DEFAULT 0,
            is_delisted     INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (ticker, market, trade_date)
        );
        CREATE INDEX idx_bars_ticker_date ON market_daily_bars(ticker, market, trade_date);

        CREATE TABLE tradable_universe (
            ticker          TEXT NOT NULL,
            market          TEXT NOT NULL,
            effective_from  INTEGER NOT NULL,
            effective_to    INTEGER NOT NULL DEFAULT 99999999,
            is_active       INTEGER NOT NULL DEFAULT 1,
            PRIMARY KEY (ticker, market, effective_from)
        );
        CREATE INDEX idx_universe_ticker ON tradable_universe(ticker, market);

        CREATE TABLE trading_calendar (
            market          TEXT NOT NULL,
            trade_date      INTEGER NOT NULL,
            is_trading_day  INTEGER NOT NULL,
            PRIMARY KEY (market, trade_date)
        );

        CREATE TABLE market_indices (
            index_code              TEXT NOT NULL,
            market                  TEXT NOT NULL,
            trade_date              INTEGER NOT NULL,
            open                    INTEGER,
            high                    INTEGER,
            low                     INTEGER,
            close                   INTEGER,
            published_at            TEXT,
            point_in_time_ready     INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (index_code, market, trade_date)
        );

        CREATE INDEX idx_bars_date ON market_daily_bars(trade_date);

        CREATE TABLE securities (
            ticker          TEXT NOT NULL,
            market          TEXT NOT NULL,
            name            TEXT NOT NULL,
            valid_from      INTEGER NOT NULL,
            valid_to        INTEGER NOT NULL,
            PRIMARY KEY (ticker, market, valid_from)
        );

        CREATE TABLE market_sqlite_meta (
            key     TEXT PRIMARY KEY,
            value   TEXT NOT NULL
        );
        """
    )


def load_daily_bars_and_universe(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection,
                                  start: str, end: str, eligibility_mode: str,
                                  source_dir: Path = NORMALIZED_DIR) -> int:
    rows = duck.execute(
        f"""
        SELECT
            dp.date, dp.market, dp.ticker, dp.open, dp.high, dp.low, dp.close,
            dp.volume_shares, dp.vwap,
            ts.can_buy, ts.can_sell, ts.can_buy_baseline, ts.can_sell_baseline,
            ts.is_listed
        FROM '{source_dir}/daily_prices.parquet' dp
        LEFT JOIN '{source_dir}/trading_status.parquet' ts
            ON dp.date = ts.date AND dp.market = ts.market AND dp.ticker = ts.ticker
        WHERE dp.date >= ? AND dp.date <= ?
        ORDER BY dp.ticker, dp.market, dp.date
        """,
        [start, end],
    ).fetchall()

    bar_records = []
    universe_range: dict[tuple[str, str], list[int]] = {}

    for (date, market, ticker, o, h, l, c, volume, vwap, can_buy, can_sell, can_buy_baseline,
         can_sell_baseline, is_listed) in rows:
        trade_date = to_yyyymmdd(date)

        if eligibility_mode == "strict":
            tradable = bool(can_buy) and bool(can_sell)
        else:  # baseline (default; see config/market.yaml)
            tradable = bool(can_buy_baseline) and bool(can_sell_baseline)
        is_suspended = 0 if tradable else 1
        is_delisted = 0 if (is_listed is None or bool(is_listed)) else 1

        bar_records.append(
            (
                ticker, market, trade_date,
                scale_price(o), scale_price(h), scale_price(l), scale_price(c),
                int(volume) if volume is not None else None,
                scale_price(vwap),
                is_suspended, is_delisted,
            )
        )

        key = (ticker, market)
        rng = universe_range.setdefault(key, [trade_date, trade_date])
        if trade_date < rng[0]:
            rng[0] = trade_date
        if trade_date > rng[1]:
            rng[1] = trade_date

    conn.executemany(
        "INSERT INTO market_daily_bars (ticker, market, trade_date, open, high, low, close, "
        "volume, vwap, is_suspended, is_delisted) VALUES (?,?,?,?,?,?,?,?,?,?,?)",
        bar_records,
    )

    universe_records = [
        (ticker, market, rng[0], rng[1], 1) for (ticker, market), rng in universe_range.items()
    ]
    conn.executemany(
        "INSERT INTO tradable_universe (ticker, market, effective_from, effective_to, is_active) "
        "VALUES (?,?,?,?,?)",
        universe_records,
    )

    return len(bar_records)


def load_trading_calendar(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection,
                           start: str, end: str, source_dir: Path = NORMALIZED_DIR) -> int:
    rows = duck.execute(
        f"""
        SELECT market, date, is_trading_day
        FROM '{source_dir}/trading_calendar.parquet'
        WHERE date >= ? AND date <= ?
        ORDER BY market, date
        """,
        [start, end],
    ).fetchall()
    records = [(market, to_yyyymmdd(date), 1 if is_trading_day else 0) for market, date, is_trading_day in rows]
    conn.executemany(
        "INSERT INTO trading_calendar (market, trade_date, is_trading_day) VALUES (?,?,?)",
        records,
    )
    return len(records)


def load_market_indices(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection,
                         start: str, end: str, source_dir: Path = NORMALIZED_DIR) -> int:
    """Imports market_indices for TWSE, TPEX and US. The point-in-time
    filtering (US rows only when trade_date < T) is the reader's job; see
    the module docstring."""
    return _insert_market_indices(conn, duck, source_dir / "market_indices.parquet",
                                  "date >= ? AND date <= ?", [start, end])


def _insert_market_indices(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection, path: Path,
                           where: str, params: list) -> int:
    rows = duck.execute(
        f"""
        SELECT index_code, market, date, open, high, low, close,
               published_at, point_in_time_ready
        FROM '{path}'
        WHERE {where}
        ORDER BY index_code, market, date
        """,
        params,
    ).fetchall()
    records = [
        (
            index_code, market, to_yyyymmdd(date),
            scale_price(o), scale_price(h), scale_price(l), scale_price(c),
            published_at, 1 if point_in_time_ready else 0,
        )
        for index_code, market, date, o, h, l, c, published_at, point_in_time_ready in rows
    ]
    conn.executemany(
        "INSERT INTO market_indices (index_code, market, trade_date, open, high, low, close, "
        "published_at, point_in_time_ready) VALUES (?,?,?,?,?,?,?,?,?)",
        records,
    )
    return len(records)


def load_securities(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection,
                    source_dir: Path = NORMALIZED_DIR) -> int:
    rows = duck.execute(
        f"""
        SELECT ticker, market, name, valid_from, valid_to
        FROM '{source_dir}/securities.parquet'
        WHERE name IS NOT NULL
        ORDER BY ticker, market, valid_from
        """
    ).fetchall()
    records = [
        (
            ticker, market, name,
            to_yyyymmdd(valid_from) if valid_from is not None else 0,
            to_yyyymmdd(valid_to) if valid_to is not None else 99999999,
        )
        for ticker, market, name, valid_from, valid_to in rows
    ]
    conn.executemany(
        "INSERT OR REPLACE INTO securities (ticker, market, name, valid_from, valid_to) "
        "VALUES (?,?,?,?,?)",
        records,
    )
    return len(records)


def load_warmup_bars(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection, path: Path,
                     warmup_start: str, start: str) -> tuple[int, int | None]:
    """Warm-up rows (warmup_start <= date < start) into market_daily_bars.
    is_suspended is forced to 1 so a warm-up bar can never fill an order;
    is_delisted is 0 because the builder keeps only rows inside an
    ordinary-share listing interval. tradable_universe is NOT touched.
    Returns (rows inserted, first trade_date or None)."""
    rows = duck.execute(
        f"""
        SELECT date, market, ticker, open, high, low, close, volume_shares, vwap
        FROM '{path}'
        WHERE date >= ? AND date < ?
        ORDER BY ticker, market, date
        """,
        [warmup_start, start],
    ).fetchall()
    records = [
        (
            ticker, market, to_yyyymmdd(date),
            scale_price(o), scale_price(h), scale_price(l), scale_price(c),
            int(volume) if volume is not None else None,
            scale_price(vwap),
            1, 0,
        )
        for date, market, ticker, o, h, l, c, volume, vwap in rows
    ]
    conn.executemany(
        "INSERT INTO market_daily_bars (ticker, market, trade_date, open, high, low, close, "
        "volume, vwap, is_suspended, is_delisted) VALUES (?,?,?,?,?,?,?,?,?,?,?)",
        records,
    )
    first = min((r[2] for r in records), default=None)
    return len(records), first


def load_warmup_calendar(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection, calendar_path: Path,
                         bars_path: Path, warmup_start: str, start: str) -> tuple[int, str]:
    """Warm-up trading_calendar rows. Prefers the builder's calendar file
    (official schedules cross-checked with observed index rows); falls back
    to the warm-up bars (a market traded on a date iff it has bars that day;
    non-trading days then simply have no row). Returns (rows, source)."""
    if calendar_path.exists():
        rows = duck.execute(
            f"""
            SELECT market, date, is_trading_day
            FROM '{calendar_path}'
            WHERE date >= ? AND date < ?
            ORDER BY market, date
            """,
            [warmup_start, start],
        ).fetchall()
        source = calendar_path.name
    elif bars_path.exists():
        rows = duck.execute(
            f"""
            SELECT DISTINCT market, date, TRUE
            FROM '{bars_path}'
            WHERE date >= ? AND date < ?
            ORDER BY market, date
            """,
            [warmup_start, start],
        ).fetchall()
        source = bars_path.name + " (derived: dates with bars)"
    else:
        return 0, "none"
    records = [(market, to_yyyymmdd(date), 1 if is_trading_day else 0) for market, date, is_trading_day in rows]
    conn.executemany(
        "INSERT INTO trading_calendar (market, trade_date, is_trading_day) VALUES (?,?,?)",
        records,
    )
    return len(records), source


def load_warmup_indices(conn: sqlite3.Connection, duck: duckdb.DuckDBPyConnection, path: Path,
                        warmup_start: str, start: str) -> int:
    """Warm-up index rows (warmup_start <= date < start). The reader's
    point-in-time rule applies unchanged: a US row dated 2025-11-25 is what
    the agent sees for US markets on Taiwan day 2025-11-26."""
    return _insert_market_indices(conn, duck, path, "date >= ? AND date < ?", [warmup_start, start])


def main(argv: list[str] | None = None) -> int:
    default_start, default_end, default_mode = read_market_yaml_dates()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", default=str(REPO_ROOT / "data" / "market.sqlite"))
    parser.add_argument("--start", default=default_start, help="YYYY-MM-DD, inclusive")
    parser.add_argument("--end", default=default_end, help="YYYY-MM-DD, inclusive")
    parser.add_argument("--eligibility-mode", default=default_mode, choices=["baseline", "strict"],
                         help="which can_buy/can_sell pair to derive is_suspended from")
    parser.add_argument("--warmup-start", default=read_market_yaml_warmup_start(),
                        help="YYYY-MM-DD, inclusive; warm-up rows are loaded for [warmup-start, start)")
    parser.add_argument("--no-warmup", action="store_true",
                        help="ignore the warm-up files (reproduces the pre-warm-up database)")
    parser.add_argument("--normalized-dir", default=str(NORMALIZED_DIR),
                        help="directory with the normalized delivered tables")
    parser.add_argument("--warmup-dir", default=str(WARMUP_DIR),
                        help="directory with warmup_*.parquet from build_warmup_prices.py")
    args = parser.parse_args(argv)

    normalized_dir = Path(args.normalized_dir)
    warmup_dir = Path(args.warmup_dir)
    if not normalized_dir.exists():
        print(f"error: {normalized_dir} not found", file=sys.stderr)
        return 1

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    warmup_bars_path = warmup_dir / WARMUP_PRICES_NAME
    warmup_idx_path = warmup_dir / WARMUP_INDICES_NAME
    warmup_cal_path = warmup_dir / WARMUP_CALENDAR_NAME
    use_warmup = not args.no_warmup and (warmup_bars_path.exists() or warmup_idx_path.exists())

    duck = duckdb.connect()

    conn = sqlite3.connect(str(out_path))
    num_wbars = num_wcal = num_widx = 0
    wcal_source = "none"
    first_warmup = None
    try:
        build_schema(conn)
        num_bars = load_daily_bars_and_universe(conn, duck, args.start, args.end, args.eligibility_mode,
                                                normalized_dir)
        num_cal = load_trading_calendar(conn, duck, args.start, args.end, normalized_dir)
        num_idx = load_market_indices(conn, duck, args.start, args.end, normalized_dir)
        num_sec = load_securities(conn, duck, normalized_dir)

        if use_warmup:
            if warmup_bars_path.exists():
                num_wbars, first_warmup = load_warmup_bars(conn, duck, warmup_bars_path, args.warmup_start,
                                                           args.start)
            num_wcal, wcal_source = load_warmup_calendar(conn, duck, warmup_cal_path, warmup_bars_path,
                                                         args.warmup_start, args.start)
            if warmup_idx_path.exists():
                num_widx = load_warmup_indices(conn, duck, warmup_idx_path, args.warmup_start, args.start)
                if first_warmup is None and num_widx:
                    first_warmup = conn.execute(
                        "SELECT MIN(trade_date) FROM market_indices WHERE trade_date < ?",
                        (to_yyyymmdd(args.start),)).fetchone()[0]

        warmup_start_loaded = args.start
        if first_warmup is not None:
            s = str(first_warmup)
            warmup_start_loaded = f"{s[:4]}-{s[4:6]}-{s[6:8]}"

        meta = [
            ("start", args.start),
            ("end", args.end),
            ("warmup_start", warmup_start_loaded),
            ("eligibility_mode", args.eligibility_mode),
            ("generated_at_utc", datetime.now(timezone.utc).isoformat()),
            ("num_market_daily_bars", str(num_bars + num_wbars)),
            ("num_trading_calendar_rows", str(num_cal + num_wcal)),
            ("num_market_indices_rows", str(num_idx + num_widx)),
            ("num_securities_rows", str(num_sec)),
            ("source", "data/normalized/{daily_prices,trading_status,trading_calendar,market_indices,securities}.parquet"),
        ]
        if use_warmup:
            meta += [
                ("num_warmup_market_daily_bars", str(num_wbars)),
                ("num_warmup_trading_calendar_rows", str(num_wcal)),
                ("num_warmup_market_indices_rows", str(num_widx)),
                ("warmup_source", f"{warmup_dir}/warmup_*.parquet; calendar from {wcal_source}"),
                ("warmup_rule", "warm-up bars have is_suspended=1; tradable_universe excludes them"),
            ]
        conn.executemany("INSERT INTO market_sqlite_meta (key, value) VALUES (?, ?)", meta)
        conn.commit()
    finally:
        conn.close()
        duck.close()

    print(f"wrote {out_path}")
    print(f"  range             : {args.start} .. {args.end}")
    print(f"  warm-up           : {'off' if not use_warmup else warmup_start_loaded + ' .. before ' + args.start}")
    print(f"  eligibility_mode  : {args.eligibility_mode}")
    print(f"  market_daily_bars : {num_bars + num_wbars} rows ({num_wbars} warm-up)")
    print(f"  trading_calendar  : {num_cal + num_wcal} rows ({num_wcal} warm-up, from {wcal_source})")
    print(f"  market_indices    : {num_idx + num_widx} rows (TWSE, TPEX, US; {num_widx} warm-up)")
    print(f"  securities        : {num_sec} rows")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
