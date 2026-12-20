#!/usr/bin/env python3
"""
build_warmup_prices.py

Builds the warm-up price history that the agent sees before the backtest
starts. The delivered market-data tables (data/raw/market-data/*.parquet)
begin exactly on backtest_start (2025-11-26), so during the first weeks of
the backtest the 20- and 60-day lookbacks in the agent's snapshot were
"n/a". The official daily exchange files the delivery was built from go
back to January 2025; this script rebuilds the same tables from them for
warmup_start <= date < backtest_start and writes them as NEW files:

    data/raw/market-data/warmup_daily_prices.parquet    (daily_prices layout)
    data/raw/market-data/warmup_market_indices.parquet  (market_indices layout)
    data/raw/market-data/warmup_trading_calendar.parquet (trading_calendar layout)

The delivered eight tables are never touched. Nothing is estimated: a value
that the raw files do not contain stays NULL.

Where the logic comes from (and why it is copied, not imported)
---------------------------------------------------------------
The delivered tables were produced by scripts in
/Volumes/Creator Pro/market-data/metadata/. None of them can be imported:
they run at import time, hard-code their date range from
specification.json, read the original download folder rather than the
archived zips, and write into the (read-only) delivery tree. The relevant
logic is therefore copied here, as literally as possible:

  * daily prices  <- build_market_v1.py: the decimal/price/integer token
    parsers, the candidate-ticker rule (4 digits, not starting with 0, TWSE
    TDRs 9103/9105/9110/9136 excluded), the table selection (a table that has
    the code field and 成交股數), the field names per market, the duplicate-key
    check, and VWAP = turnover_twd / volume_shares quantized to 4 decimals
    (default ROUND_HALF_EVEN), NULL when volume is 0. VWAP matters because the
    bank executes at VWAP; warm-up rows are never traded, but the definition
    is kept identical anyway.
  * indices and calendar <- build_indices_calendar.py: the index decimal
    parser, the "add / enrich" accumulator (a close-only source first, then
    an OHLC source that replaces the row and records a conflict when the
    closes differ), and the calendar rule "scheduled weekday-not-holiday
    must agree with an observed index row, otherwise the state is unknown".

What differs from the delivery build, and why
---------------------------------------------
  * Input location. build_market_v1.py read the loose JSON files in the
    original download folder and zipped them into raw/<market>/YYYY-MM.zip
    ("archives contain original bytes"). This script reads the zips.
    source_file is therefore "<zip path>::<member name>" instead of the
    original loose-file path; the member name equals the original file name,
    which is what the overlap check compares.
  * Ordinary-share membership. In the delivered period build_market_v1's
    candidate rule happened to coincide with ordinary shares
    (version_securities.py asserted every price row falls inside an
    ordinary-share membership interval). Before 2025-11-26 the candidate rule
    also lets through securities that were delisted before the backtest and
    were never classified. Warm-up rows are therefore kept only when
    (market, ticker) has an ordinary-share row in the delivered
    securities.parquet and listed_date <= date (< delisted_date when set).
    Everything dropped is counted in the build report.
  * TAIEX close. The delivery took the TAIEX close from a CSV in the original
    download folder and then replaced the row with OHLC from
    raw/twse/indices/taiex_YYYYMM.json. Those monthly files only exist from
    2025-11 on, so for earlier warm-up days the close comes from the TAIEX row
    of the official MI_INDEX daily file (the same zips the prices come from)
    and open/high/low stay NULL. The overlap check verifies that MI_INDEX
    close against the delivered close.
  * TPEX:OTC is read from the original download folder
    (ORIGINAL_DIR/櫃買大盤日開高低收.csv and 櫃買大盤與類股收盤指數.csv),
    exactly the files build_indices_calendar.py used. They are not archived
    on the external drive.
  * US indices come from raw/us/original_source.zip, which holds a
    byte-identical copy of the CSV the delivery used.
  * Calendar schedules for 2025 that the delivery build did not need are
    transcribed here from the same raw sources (TPEX 2025 holiday PDF, NYSE
    2025 holiday page, the 2025-01-09 US closure documented in
    raw/us/original_source.zip/資料說明.md).

Usage:
    python -m sinopac.etl.build_warmup_prices
        writes the three warm-up files for [warmup_start, backtest_start)
    python -m sinopac.etl.build_warmup_prices \
        --verify --start 2025-11-26 --end 2026-11-26 [--report out.json]
        rebuilds the delivered period and compares it with the delivered
        tables row by row; writes nothing except the optional report.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import collections
import csv
import datetime as dt
import io
import json
import re
import sys
import zipfile
from decimal import ROUND_HALF_EVEN, Decimal, InvalidOperation
from pathlib import Path
from typing import Iterable, Iterator
from zoneinfo import ZoneInfo

import pyarrow as pa
import pyarrow.parquet as pq

MARKET_YAML_PATH = REPO_ROOT / "config" / "market.yaml"
DELIVERY_DIR = REPO_ROOT / "data" / "raw" / "market-data"
MARKET_DATA_ROOT = Path("/Volumes/Creator Pro/market-data")
# The original download folder of the delivery; it moved from ~/Documents/玉山AI cup to this drive.
ORIGINAL_DIR = Path("/Volumes/KINGSTON/玉山AI cup/全市場行情_20250101_20261125")

WARMUP_PRICES_NAME = "warmup_daily_prices.parquet"
WARMUP_INDICES_NAME = "warmup_market_indices.parquet"
WARMUP_CALENDAR_NAME = "warmup_trading_calendar.parquet"

# Index series shown to the agent (see src/snapshot_builder.c).
TW_INDEX_CODES = ("TWSE:TAIEX", "TPEX:OTC")
US_INDEX_CODES = ("^GSPC", "^IXIC", "^SOX", "^VIX")

# ---------------------------------------------------------------------------
# Schemas: identical to the delivered tables.
# ---------------------------------------------------------------------------
_S, _D, _P, _I = pa.string(), pa.date32(), pa.decimal128(18, 4), pa.int64()
DAILY_PRICES_SCHEMA = pa.schema([
    ("date", _D), ("market", _S), ("ticker", _S), ("open", _P), ("high", _P), ("low", _P),
    ("close", _P), ("volume_shares", _I), ("turnover_twd", _I), ("vwap", _P),
    ("source_file", _S), ("source_table", _I), ("source_row", _I),
])
MARKET_INDICES_SCHEMA = pa.schema([
    ("index_code", _S), ("market", _S), ("date", _D), ("open", _P), ("high", _P), ("low", _P),
    ("close", _P), ("published_at", _S), ("source_file", _S), ("source_row", _I),
    ("price_validation_status", _S), ("publication_time_status", _S),
    ("point_in_time_ready", pa.bool_()),
])
TRADING_CALENDAR_SCHEMA = pa.schema([
    ("market", _S), ("date", _D), ("is_trading_day", pa.bool_()), ("session_close_at", _S),
    ("source_file", _S), ("validation_status", _S),
])

# ---------------------------------------------------------------------------
# Token parsers, copied from build_market_v1.py (decimal / price / integer).
# ---------------------------------------------------------------------------


def decimal_token(v) -> Decimal | None:
    s = str(v).replace(",", "").strip()
    if s in ["", "--", "---", "----", "-", "None"]:
        return None
    return Decimal(s)


def price(v) -> Decimal | None:
    x = decimal_token(v)
    return None if x is None else x.quantize(Decimal(".0001"), rounding=ROUND_HALF_EVEN)


def integer(v) -> int | None:
    x = decimal_token(v)
    if x is None:
        return None
    if x != int(x):
        raise ValueError("noninteger " + str(v))
    return int(x)


def vwap(turnover: int | None, volume: int | None) -> Decimal | None:
    """turnover / volume, 4 decimals, exactly as build_market_v1.py: NULL when
    volume is 0 or missing (no trade, no average price) or turnover missing."""
    if volume and turnover is not None:
        return (Decimal(turnover) / Decimal(volume)).quantize(Decimal(".0001"))
    return None


def is_candidate_ticker(market: str, ticker: str) -> bool:
    """build_market_v1.py's candidate universe: 4-digit codes not starting with
    0 (ETFs, warrants, preferred shares and the like have other shapes), minus
    the four TWSE TDRs that do look like ordinary codes. market is lower case
    ('twse' / 'tpex') as in the source script."""
    if len(ticker) != 4 or not ticker.isdigit() or ticker.startswith("0"):
        return False
    if market == "twse" and ticker in {"9103", "9105", "9110", "9136"}:
        return False
    return True


def parse_daily_quotes(payload: dict, market: str, date: str, source_file: str,
                       counts: collections.Counter | None = None) -> list[dict]:
    """One official daily file -> daily_prices rows. The loop body is
    build_market_v1.py's, unchanged apart from collecting counters into the
    optional `counts`."""
    counts = counts if counts is not None else collections.Counter()
    out = []
    code = "證券代號" if market == "twse" else "代號"
    for table_ix, table in enumerate(payload.get("tables", [])):
        fields = table.get("fields", []) or []
        if code not in fields or "成交股數" not in fields:
            continue
        for ix, values in enumerate(table.get("data", []), 1):
            r = dict(zip(fields, values))
            ticker = r[code].strip()
            if not is_candidate_ticker(market, ticker):
                counts["excluded_non_candidate_rows"] += 1
                continue
            volume = integer(r.get("成交股數"))
            turnover = integer(r.get("成交金額", r.get("成交金額(元)")))
            vals = [price(r.get(k + "價" if market == "twse" else k)) for k in ["開盤", "最高", "最低", "收盤"]]
            if all(x is not None for x in vals):
                o, h, l, c = vals
                if not l <= o <= h or not l <= c <= h:
                    counts["ohlc_errors"] += 1
            for k, v in zip(["open", "high", "low", "close"], vals):
                if v is None:
                    counts["missing_" + k] += 1
            if volume is not None and volume < 0:
                counts["negative_volume"] += 1
            out.append(dict(zip(DAILY_PRICES_SCHEMA.names, [
                dt.date.fromisoformat(date), market.upper(), ticker, *vals, volume, turnover,
                vwap(turnover, volume), source_file, table_ix, ix,
            ])))
    return out


# ---------------------------------------------------------------------------
# Reading the archived daily files.
# ---------------------------------------------------------------------------
DAILY_MEMBER_RE = re.compile(r"^(twse|tpex)_(\d{4}-\d{2}-\d{2})\.json$")
# The 2026-11-26 files were added later in a separate archive under these names.
SUPPLEMENT_MEMBERS = {"twse": "twse日行情及指數.json", "tpex": "tpex日行情.json"}
SUPPLEMENT_DATE = "2026-11-26"


def member_name(info: zipfile.ZipInfo) -> str:
    """Zip entries without the UTF-8 flag are decoded by Python as cp437; the
    supplement archives store UTF-8 Chinese names that way."""
    if info.flag_bits & 0x800:
        return info.filename
    try:
        return info.filename.encode("cp437").decode("utf-8")
    except (UnicodeEncodeError, UnicodeDecodeError):
        return info.filename


def months_between(start: str, end: str) -> list[str]:
    y, m = int(start[:4]), int(start[5:7])
    out = []
    while f"{y:04}-{m:02}" <= end[:7]:
        out.append(f"{y:04}-{m:02}")
        y, m = (y + 1, 1) if m == 12 else (y, m + 1)
    return out


def iter_daily_payloads(raw_root: Path, market: str, start: str, end: str) -> Iterator[tuple[str, str, str, dict]]:
    """Yields (date, member, source_file, payload) for every archived daily
    file of `market` with start <= date <= end, in date order. Raises if two
    archives hold a file for the same date (build_market_v1 would have raised
    on the duplicate keys)."""
    found: list[tuple[str, Path, zipfile.ZipInfo, str]] = []
    for month in months_between(start, end):
        archive = raw_root / market / f"{month}.zip"
        if not archive.exists():
            continue
        with zipfile.ZipFile(archive) as z:
            for info in z.infolist():
                name = member_name(info)
                m = DAILY_MEMBER_RE.match(name)
                if m and m.group(1) == market and start <= m.group(2) <= end:
                    found.append((m.group(2), archive, info, name))
    if start <= SUPPLEMENT_DATE <= end:
        archive = raw_root / market / "2026-11-supplement.zip"
        if archive.exists():
            with zipfile.ZipFile(archive) as z:
                for info in z.infolist():
                    if member_name(info) == SUPPLEMENT_MEMBERS[market]:
                        found.append((SUPPLEMENT_DATE, archive, info, SUPPLEMENT_MEMBERS[market]))
    dates = [f[0] for f in found]
    dup = sorted({d for d in dates if dates.count(d) > 1})
    if dup:
        raise ValueError(f"{market}: more than one archived file for {dup}")
    for date, archive, info, name in sorted(found, key=lambda f: f[0]):
        with zipfile.ZipFile(archive) as z:
            payload = json.loads(z.read(info))
        yield date, name, f"{archive}::{name}", payload


def build_daily_prices(raw_root: Path, start: str, end: str) -> tuple[list[dict], dict]:
    """All candidate rows for [start, end], TWSE first then TPEX, each in date
    order (the order build_market_v1 wrote them in). Also returns per-day row
    counts so empty days can be checked against the calendar."""
    rows: list[dict] = []
    counts: collections.Counter = collections.Counter()
    per_day: dict[str, dict[str, int]] = {"TWSE": {}, "TPEX": {}}
    seen: set = set()
    for market in ["twse", "tpex"]:
        for date, _name, source_file, payload in iter_daily_payloads(raw_root, market, start, end):
            batch = parse_daily_quotes(payload, market, date, source_file, counts)
            for r in batch:
                key = (date, r["market"], r["ticker"])
                if key in seen:
                    raise ValueError("duplicate " + str(key))
                seen.add(key)
            per_day[market.upper()][date] = len(batch)
            counts[market + "_rows"] += len(batch)
            rows.extend(batch)
    return rows, {"counts": dict(counts), "rows_per_day": per_day}


def load_ordinary_membership(securities_path: Path) -> dict[tuple[str, str], tuple[dt.date, dt.date | None]]:
    """(market, ticker) -> (listed_date, delisted_date) for ordinary shares in
    the delivered securities table. Name versions share the same dates."""
    out = {}
    for r in pq.read_table(securities_path, columns=["market", "ticker", "security_type", "listed_date",
                                                      "delisted_date"]).to_pylist():
        if r["security_type"] != "ordinary_share":
            continue
        out[(r["market"], r["ticker"])] = (r["listed_date"], r["delisted_date"])
    return out


def filter_ordinary_membership(rows: list[dict], membership: dict) -> tuple[list[dict], dict]:
    """Keeps rows inside an ordinary-share membership interval
    [listed_date, delisted_date). See the module docstring for why."""
    kept, dropped_pairs, before_listing = [], collections.Counter(), collections.Counter()
    for r in rows:
        k = (r["market"], r["ticker"])
        mem = membership.get(k)
        if mem is None:
            dropped_pairs[k] += 1
            continue
        listed, delisted = mem
        if (listed is not None and r["date"] < listed) or (delisted is not None and r["date"] >= delisted):
            before_listing[k] += 1
            continue
        kept.append(r)
    report = {
        "rows_in": len(rows), "rows_kept": len(kept),
        "rows_dropped_not_in_securities": sum(dropped_pairs.values()),
        "pairs_dropped_not_in_securities": len(dropped_pairs),
        "rows_dropped_outside_membership_interval": sum(before_listing.values()),
        "pairs_dropped_outside_membership_interval": len(before_listing),
        "dropped_pairs_not_in_securities": sorted(f"{m}:{t}" for m, t in dropped_pairs),
        "dropped_pairs_outside_interval": {f"{m}:{t}": n for (m, t), n in sorted(before_listing.items())},
    }
    return kept, report


# ---------------------------------------------------------------------------
# Indices, after build_indices_calendar.py.
# ---------------------------------------------------------------------------


def index_dec(x) -> Decimal | None:
    """build_indices_calendar.py's dec(): note it quantizes with the default
    context rounding (ROUND_HALF_EVEN) and treats N/A/null as missing."""
    if x is None or str(x).strip() in ("", "--", "---", "N/A", "null"):
        return None
    try:
        return Decimal(str(x).replace(",", "").strip()).quantize(Decimal(".0001"))
    except InvalidOperation:
        raise ValueError(f"Unrecognized numeric token {x!r}")


class IndexAccumulator:
    """build_indices_calendar.py's add(): the first source for a (date, code)
    wins unless a later call passes enrich=True, which replaces the row; a
    differing close between sources is recorded as a conflict either way."""

    def __init__(self, start: str, end: str):
        self.start, self.end = start, end
        self.rows: dict[tuple[str, str], dict] = {}
        self.conflicts: list[dict] = []

    def add(self, market: str, code: str, d: str, vals, source_file: str, line: int, enrich: bool = False) -> None:
        if not self.start <= d <= self.end:
            return
        key = (d, code)
        entry = dict(index_code=code, market=market, date=dt.date.fromisoformat(d),
                     **{k: index_dec(v) for k, v in zip(["open", "high", "low", "close"], vals)},
                     published_at=None, source_file=str(source_file), source_row=line)
        if key in self.rows:
            old = self.rows[key]
            if old["close"] != entry["close"]:
                self.conflicts.append({"date": d, "index_code": code, "old": str(old["close"]),
                                       "new": str(entry["close"])})
            if not enrich:
                return
        self.rows[key] = entry

    def table_rows(self) -> list[dict]:
        out = []
        for k in sorted(self.rows):
            r = dict(self.rows[k])
            # Status columns as in the delivered market_indices table.
            r["price_validation_status"] = ("source_close_missing" if r["close"] is None
                                            else "passed_available_price_checks")
            r["publication_time_status"] = "missing_not_verified"
            r["point_in_time_ready"] = False
            out.append(r)
        return out


def taiex_close_from_mi_index(payload: dict) -> tuple[str | None, int] | None:
    """The 發行量加權股價指數 row of the MI_INDEX price-index table:
    (raw close token, 1-based row number) or None if the file has no such row
    (holiday files have no tables)."""
    for table in payload.get("tables", []):
        fields = table.get("fields") or []
        if not fields or fields[0] != "指數" or "收盤指數" not in fields:
            continue
        for ix, values in enumerate(table.get("data", []), 1):
            r = dict(zip(fields, values))
            if str(r["指數"]).strip() == "發行量加權股價指數":
                return r["收盤指數"], ix
    return None


def read_csv_rows(data: bytes) -> Iterator[tuple[int, dict]]:
    """build_indices_calendar.py's read(): utf-8-sig, line numbers from 2."""
    h = io.StringIO(data.decode("utf-8-sig"))
    for n, r in enumerate(csv.DictReader(h), 2):
        yield n, r


def build_indices(raw_root: Path, original_dir: Path, start: str, end: str) -> tuple[list[dict], dict]:
    acc = IndexAccumulator(start, end)
    missing_sources = []

    # TWSE:TAIEX close from the official MI_INDEX daily files (close only).
    for d, _name, source_file, payload in iter_daily_payloads(raw_root, "twse", start, end):
        hit = taiex_close_from_mi_index(payload)
        if hit is not None:
            acc.add("TWSE", "TWSE:TAIEX", d, [None, None, None, hit[0]], source_file, hit[1])

    # TPEX:OTC: close-only source, then the OHLC source with enrich (as delivered).
    f = original_dir / "櫃買大盤與類股收盤指數.csv"
    if f.exists():
        for line, r in read_csv_rows(f.read_bytes()):
            if r["指數名稱"] == "櫃買指數":
                acc.add("TPEX", "TPEX:OTC", r["日期"], [None, None, None, r["收盤指數"]], f, line)
    else:
        missing_sources.append(str(f))
    f = original_dir / "櫃買大盤日開高低收.csv"
    if f.exists():
        for line, r in read_csv_rows(f.read_bytes()):
            acc.add("TPEX", "TPEX:OTC", r["日期"], [r[k] for k in ["開盤指數", "最高指數", "最低指數", "收盤指數"]],
                    f, line, enrich=True)
    else:
        missing_sources.append(str(f))

    # US: byte-identical copy of the delivery's CSV inside raw/us/original_source.zip.
    archive = raw_root / "us" / "original_source.zip"
    with zipfile.ZipFile(archive) as z:
        info = next(i for i in z.infolist() if member_name(i) == "美股七指數_日行情.csv")
        for line, r in read_csv_rows(z.read(info)):
            if r["symbol"] in US_INDEX_CODES:
                acc.add("US", r["symbol"], r["date"], [r[k] for k in ["open", "high", "low", "close"]],
                        f"{archive}::美股七指數_日行情.csv", line)

    # 2026-11-26 supplement (only relevant to the overlap check).
    f = original_dir / "補充_20261126" / "tpex大盤_0.csv"
    if start <= SUPPLEMENT_DATE <= end and f.exists():
        for line, r in read_csv_rows(f.read_bytes()):
            acc.add("TPEX", "TPEX:OTC", r["查詢日期"], [r[k] for k in ["開市", "最高", "最低", "收市"]], f, line,
                    enrich=True)

    # TAIEX OHLC from the monthly MI_5MINS_HIST files where they exist (2025-11 on).
    for f in sorted((raw_root / "twse" / "indices").glob("taiex_??????.json")):
        j = json.loads(f.read_text())
        assert j.get("stat") == "OK", f
        for line, r in enumerate(j["data"], 1):
            y, m, d = map(int, r[0].split("/"))
            acc.add("TWSE", "TWSE:TAIEX", f"{y + 1911:04}-{m:02}-{d:02}", r[1:5], f, line, enrich=True)

    return acc.table_rows(), {"conflicting_source_closes": acc.conflicts, "missing_sources": missing_sources}


# ---------------------------------------------------------------------------
# Calendar, after build_indices_calendar.py.
# ---------------------------------------------------------------------------
# TPEX stock-market closures. 2025: transcribed from raw/tpex/calendar/holidays_2025.pdf
# (修正版; 1/23-1/24 "市場無交易，僅辦理給付結算", 9/29, 10/24 補假 included; 1/1 and
# weekend dates omitted because weekends are closed anyway). 2026 and the two special
# closures: copied from build_indices_calendar.py.
TPEX_HOLIDAYS = set(
    "2025-01-01 2025-01-23 2025-01-24 2025-01-27 2025-01-28 2025-01-29 2025-01-30 2025-01-31 "
    "2025-02-28 2025-04-03 2025-04-04 2025-05-01 2025-05-30 2025-09-29 2025-10-06 2025-10-10 "
    "2025-10-24 "
    "2025-12-25 2026-01-01 2026-02-12 2026-02-13 2026-02-15 2026-02-16 2026-02-17 2026-02-18 2026-02-19 "
    "2026-02-20 2026-02-27 2026-02-28 2026-04-03 2026-04-04 2026-04-05 2026-04-06 2026-05-01 2026-06-19 "
    "2026-09-25 2026-09-28 2026-10-09 2026-10-10 2026-10-25 2026-10-26 2026-07-10 2026-10-23".split())
# NYSE full closures. 2025: raw/us/calendar/nyse_2025_2027.html, plus 2025-01-09 (national
# day of mourning, documented in raw/us/original_source.zip/資料說明.md and in the VIX
# non-trading-day record there). 2025-11-27 onwards: copied from build_indices_calendar.py.
US_HOLIDAYS = set(
    "2025-01-01 2025-01-09 2025-01-20 2025-02-17 2025-04-18 2025-05-26 2025-06-19 2025-07-04 "
    "2025-09-01 "
    "2025-11-27 2025-12-25 2026-01-01 2026-01-19 2026-02-16 2026-04-03 2026-05-25 2026-06-19 2026-07-03 "
    "2026-09-07 2026-11-26".split())
US_EARLY_CLOSES = {"2025-07-03", "2025-11-28", "2025-12-24"}
SPECIAL_CLOSURES = {"2026-07-10", "2026-10-23"}


def twse_holidays(raw_root: Path, years: Iterable[int]) -> set[str]:
    """build_indices_calendar.py: every entry of the official holiday schedule
    except the '開始交易' / '最後交易' (first / last trading day) notes."""
    out = set()
    for y in years:
        p = raw_root / "twse" / "calendar" / f"holidays_{y}.json"
        j = json.loads(p.read_text())
        assert j["date"].startswith(str(y))
        for d, name, _desc in j["data"]:
            if "開始交易" not in name and "最後交易" not in name:
                out.add(d)
    return out | SPECIAL_CLOSURES


def calendar_source(market: str, s: str, year: int) -> str:
    if market == "US":
        return "raw/us/calendar/nyse_2025_2027.html"
    if s in SPECIAL_CLOSURES:
        return "raw/" + market.lower() + "/calendar/closure_" + s.replace("-", "") + (
            ".pdf" if market == "TWSE" else ".json")
    return f"raw/{market.lower()}/calendar/holidays_{year}" + (".json" if market == "TWSE" else ".pdf")


def build_calendar(holidays: dict[str, set[str]], observed: dict[str, set[str]], start: str,
                   end: str) -> tuple[list[dict], list[dict]]:
    """One row per market per calendar day. A day is a trading day only when
    the official schedule and an observed index row agree; when they disagree
    the state is unknown (NULL), never silently resolved."""
    cal, diff = [], []
    for market in ["TWSE", "TPEX", "US"]:
        d = dt.date.fromisoformat(start)
        while d.isoformat() <= end:
            s = d.isoformat()
            trade = d.weekday() < 5 and s not in holidays[market]
            obs = s in observed[market]
            if trade != obs:
                diff.append({"market": market, "date": s, "scheduled": trade, "observed": obs})
            state = trade if trade == obs else None
            close = None
            if state:
                t = dt.time(13 if s in US_EARLY_CLOSES else 16, 0) if market == "US" else dt.time(13, 30)
                close = dt.datetime.combine(d, t, ZoneInfo("America/New_York" if market == "US"
                                                            else "Asia/Taipei")).isoformat()
            cal.append({"market": market, "date": d, "is_trading_day": state, "session_close_at": close,
                        "source_file": calendar_source(market, s, d.year),
                        "validation_status": "cross_checked_schedule_and_observation" if state is not None
                        else "unresolved_emergency_closure_evidence"})
            d += dt.timedelta(days=1)
    return cal, diff


# ---------------------------------------------------------------------------
# Comparison with the delivered tables.
# ---------------------------------------------------------------------------


def source_file_basename(s: str | None) -> str | None:
    """Original loose-file name: the part after '::' for archive members,
    otherwise the last path component."""
    if s is None:
        return None
    return s.split("::", 1)[1] if "::" in s else Path(s).name


def compare_by_key(built: list[dict], delivered: list[dict], key: list[str], columns: list[str]) -> dict:
    """Row-by-row comparison on `key`. source_file is compared by original
    file name (see source_file_basename); every other column exactly."""
    b = {tuple(r[k] for k in key): r for r in built}
    d = {tuple(r[k] for k in key): r for r in delivered}
    if len(b) != len(built) or len(d) != len(delivered):
        raise ValueError("duplicate keys in comparison input")
    common = b.keys() & d.keys()
    mismatches = {c: 0 for c in columns}
    examples: dict[str, list] = {c: [] for c in columns}
    for k in sorted(common):
        for c in columns:
            x, y = b[k][c], d[k][c]
            if c == "source_file":
                x, y = source_file_basename(x), source_file_basename(y)
            if x != y:
                mismatches[c] += 1
                if len(examples[c]) < 5:
                    examples[c].append({"key": [str(v) for v in k], "built": str(x), "delivered": str(y)})
    return {
        "rows_built": len(b), "rows_delivered": len(d), "rows_compared": len(common),
        "only_built": len(b.keys() - d.keys()), "only_delivered": len(d.keys() - b.keys()),
        "only_built_examples": [[str(v) for v in k] for k in sorted(b.keys() - d.keys())[:5]],
        "only_delivered_examples": [[str(v) for v in k] for k in sorted(d.keys() - b.keys())[:5]],
        "mismatches_per_column": mismatches,
        "mismatch_examples": {c: e for c, e in examples.items() if e},
    }


def read_delivered(name: str, start: str, end: str, delivery_dir: Path, codes: Iterable[str] | None = None) -> list[dict]:
    t = pq.read_table(delivery_dir / name).to_pylist()
    lo, hi = dt.date.fromisoformat(start), dt.date.fromisoformat(end)
    out = [r for r in t if lo <= r["date"] <= hi]
    if codes is not None:
        codes = set(codes)
        out = [r for r in out if r["index_code"] in codes]
    return out


# ---------------------------------------------------------------------------
# Driver.
# ---------------------------------------------------------------------------


def read_market_yaml() -> dict[str, str]:
    """warmup_start / backtest_start / backtest_end from config/market.yaml,
    by regex (the project has no YAML dependency; same approach as
    load_market_sqlite.py)."""
    out = {"warmup_start": "2025-01-02", "backtest_start": "2025-11-26", "backtest_end": "2026-11-26"}
    try:
        text = MARKET_YAML_PATH.read_text(encoding="utf-8")
    except OSError:
        return out
    for key in out:
        m = re.search(rf"^{key}:\s*(\S+)", text, re.MULTILINE)
        if m:
            out[key] = m.group(1)
    return out


def build_all(raw_root: Path, original_dir: Path, securities_path: Path, start: str, end: str) -> dict:
    """Builds prices, indices and calendar for [start, end]; returns tables
    (as lists of row dicts) and a report. Pure with respect to the
    filesystem apart from reading."""
    candidates, price_stats = build_daily_prices(raw_root, start, end)
    prices, membership_report = filter_ordinary_membership(candidates, load_ordinary_membership(securities_path))
    indices, index_report = build_indices(raw_root, original_dir, start, end)

    years = range(int(start[:4]), int(end[:4]) + 1)
    holidays = {"TWSE": twse_holidays(raw_root, years), "TPEX": TPEX_HOLIDAYS, "US": US_HOLIDAYS}
    # build_indices_calendar.py observes TWSE/TPEX/US through TAIEX/OTC/^GSPC rows.
    observed = {m: {r["date"].isoformat() for r in indices if r["index_code"] == c}
                for m, c in [("TWSE", "TWSE:TAIEX"), ("TPEX", "TPEX:OTC"), ("US", "^GSPC")]}
    calendar, calendar_diff = build_calendar(holidays, observed, start, end)

    # Second, independent observation for the two TW markets: days with quote rows.
    quote_days = {m: {d for d, n in price_stats["rows_per_day"][m].items() if n > 0} for m in ["TWSE", "TPEX"]}
    cal_days = {m: {r["date"].isoformat() for r in calendar if r["market"] == m and r["is_trading_day"]}
                for m in ["TWSE", "TPEX"]}
    quote_vs_calendar = {m: {"trading_days_without_quotes": sorted(cal_days[m] - quote_days[m]),
                             "quote_days_not_trading_days": sorted(quote_days[m] - cal_days[m])}
                         for m in ["TWSE", "TPEX"]}

    report = {
        "range": [start, end],
        "candidate_price_stats": price_stats["counts"],
        "membership_filter": membership_report,
        "index": index_report,
        "calendar_schedule_observation_differences": calendar_diff,
        "quote_days_vs_calendar": quote_vs_calendar,
    }
    return {"prices": prices, "indices": indices, "calendar": calendar, "report": report}


def summarize(prices: list[dict], indices: list[dict], calendar: list[dict]) -> dict:
    by_market = collections.defaultdict(lambda: {"rows": 0, "tickers": set(), "dates": set()})
    for r in prices:
        s = by_market[r["market"]]
        s["rows"] += 1
        s["tickers"].add(r["ticker"])
        s["dates"].add(r["date"])
    out = {"prices": {m: {"rows": s["rows"], "tickers": len(s["tickers"]), "trading_days": len(s["dates"]),
                          "first": str(min(s["dates"])), "last": str(max(s["dates"]))}
                      for m, s in sorted(by_market.items())}}
    idx = collections.defaultdict(list)
    for r in indices:
        idx[r["index_code"]].append(r)
    out["indices"] = {c: {"rows": len(rs), "first": str(min(r["date"] for r in rs)),
                          "last": str(max(r["date"] for r in rs)),
                          "with_open": sum(r["open"] is not None for r in rs),
                          "null_close": sum(r["close"] is None for r in rs)} for c, rs in sorted(idx.items())}
    out["calendar"] = {m: {"days": sum(r["market"] == m for r in calendar),
                           "trading_days": sum(r["market"] == m and r["is_trading_day"] is True for r in calendar),
                           "unknown": sum(r["market"] == m and r["is_trading_day"] is None for r in calendar)}
                       for m in ["TWSE", "TPEX", "US"]}
    return out


def main(argv: list[str] | None = None) -> int:
    cfg = read_market_yaml()
    last_warmup_day = (dt.date.fromisoformat(cfg["backtest_start"]) - dt.timedelta(days=1)).isoformat()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--start", default=cfg["warmup_start"], help="YYYY-MM-DD inclusive (default: warmup_start)")
    ap.add_argument("--end", default=last_warmup_day, help="YYYY-MM-DD inclusive (default: day before backtest_start)")
    ap.add_argument("--raw-root", default=str(MARKET_DATA_ROOT / "raw"))
    ap.add_argument("--original-dir", default=str(ORIGINAL_DIR))
    ap.add_argument("--delivery-dir", default=str(DELIVERY_DIR),
                    help="delivered tables (securities.parquet is read for membership; compared in --verify)")
    ap.add_argument("--out-dir", default=str(DELIVERY_DIR), help="where the warm-up files are written")
    ap.add_argument("--verify", action="store_true",
                    help="compare the rebuilt range with the delivered tables instead of writing files")
    ap.add_argument("--report", help="write the JSON report here")
    args = ap.parse_args(argv)

    raw_root, delivery_dir = Path(args.raw_root), Path(args.delivery_dir)
    if not raw_root.exists():
        print(f"error: {raw_root} not found (is the external drive mounted?)", file=sys.stderr)
        return 1
    if not args.verify and args.end >= cfg["backtest_start"]:
        print(f"error: warm-up must end before backtest_start {cfg['backtest_start']}", file=sys.stderr)
        return 1

    built = build_all(raw_root, Path(args.original_dir), delivery_dir / "securities.parquet", args.start, args.end)
    report = built["report"]
    report["summary"] = summarize(built["prices"], built["indices"], built["calendar"])

    if args.verify:
        report["comparison"] = {
            "daily_prices": compare_by_key(
                built["prices"], read_delivered("daily_prices.parquet", args.start, args.end, delivery_dir),
                ["market", "ticker", "date"], [c for c in DAILY_PRICES_SCHEMA.names if c not in ("market", "ticker", "date")]),
            "market_indices": compare_by_key(
                built["indices"], read_delivered("market_indices.parquet", args.start, args.end, delivery_dir,
                                                 TW_INDEX_CODES + US_INDEX_CODES),
                ["index_code", "date"], [c for c in MARKET_INDICES_SCHEMA.names if c not in ("index_code", "date")]),
            "trading_calendar": compare_by_key(
                built["calendar"], read_delivered("trading_calendar.parquet", args.start, args.end, delivery_dir),
                ["market", "date"], [c for c in TRADING_CALENDAR_SCHEMA.names if c not in ("market", "date")]),
        }
    else:
        out_dir = Path(args.out_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        for rows, schema, name in [(built["prices"], DAILY_PRICES_SCHEMA, WARMUP_PRICES_NAME),
                                   (built["indices"], MARKET_INDICES_SCHEMA, WARMUP_INDICES_NAME),
                                   (built["calendar"], TRADING_CALENDAR_SCHEMA, WARMUP_CALENDAR_NAME)]:
            pq.write_table(pa.Table.from_pylist(rows, schema=schema), out_dir / name, compression="zstd")
            print(f"wrote {out_dir / name} ({len(rows)} rows)")

    text = json.dumps(report, ensure_ascii=False, indent=2, default=str)
    if args.report:
        Path(args.report).write_text(text, encoding="utf-8")
    print(json.dumps({k: report[k] for k in report if k in ("summary", "comparison", "candidate_price_stats")},
                     ensure_ascii=False, indent=2, default=str))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
