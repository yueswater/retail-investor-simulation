"""
Tests for python/etl/build_warmup_prices.py.

The pure functions are tested on small synthetic inputs. The overlap test
rebuilds part of the delivered period from the raw exchange files on the
external drive and compares it row by row with the delivered tables; it is
skipped when the drive (or the delivered tables) are not available.
"""
from __future__ import annotations

import datetime as dt
import json
import sys
import zipfile
from decimal import Decimal
from pathlib import Path

import pytest


from sinopac.etl import build_warmup_prices as bw  # noqa: E402

D = dt.date.fromisoformat


# ---------------------------------------------------------------------------
# Token parsers and VWAP
# ---------------------------------------------------------------------------


def test_price_and_integer_tokens():
    assert bw.price("1,085.5") == Decimal("1085.5000")
    for missing in ["", "--", "---", "----", "-", "None", " -- "]:
        assert bw.price(missing) is None
        assert bw.integer(missing) is None
    assert bw.integer("26,355,410") == 26355410
    with pytest.raises(ValueError):
        bw.integer("1.5")


def test_vwap_is_turnover_over_volume_half_even_and_null_without_volume():
    assert bw.vwap(5_292_043_270, 26_355_410) == (Decimal(5_292_043_270) / Decimal(26_355_410)).quantize(Decimal(".0001"))
    # 1/32 = 0.03125: half-even gives 0.0312 (half-up would give 0.0313).
    assert bw.vwap(1, 32) == Decimal("0.0312")
    assert bw.vwap(0, 0) is None
    assert bw.vwap(100, None) is None
    assert bw.vwap(None, 100) is None


def test_candidate_ticker_rule():
    assert bw.is_candidate_ticker("twse", "2330")
    assert bw.is_candidate_ticker("tpex", "9105")      # TDR exclusion is TWSE only
    assert not bw.is_candidate_ticker("twse", "9105")
    assert not bw.is_candidate_ticker("twse", "0050")  # ETF
    assert not bw.is_candidate_ticker("twse", "2881A")  # preferred share
    assert not bw.is_candidate_ticker("tpex", "006201")


# ---------------------------------------------------------------------------
# Parsing official daily files
# ---------------------------------------------------------------------------
TWSE_FIELDS = ["證券代號", "證券名稱", "成交股數", "成交筆數", "成交金額", "開盤價", "最高價", "最低價", "收盤價"]
TPEX_FIELDS = ["代號", "名稱", "收盤", "漲跌", "開盤", "最高", "最低", "均價", "成交股數", "成交金額(元)"]


def twse_payload(rows):
    return {"stat": "OK", "tables": [
        {"fields": ["指數", "收盤指數"], "data": [["寶島股價指數", "1.00"], ["發行量加權股價指數", "22,832.06"]]},
        {"fields": ["成交統計", "成交金額(元)"], "data": [["1.一般股票", "1"]]},
        {"fields": TWSE_FIELDS, "data": rows},
    ]}


def test_parse_daily_quotes_twse():
    payload = twse_payload([
        ["0050", "ETF", "100", "1", "10000", "100", "100", "100", "100"],
        ["2330", "TSMC", "1,000", "5", "1,066,000", "1,060.00", "1,070.00", "1,055.00", "1,065.00"],
        ["2317", "HonHai", "0", "0", "0", "--", "--", "--", "--"],
        ["9105", "TDR", "10", "1", "100", "10", "10", "10", "10"],
    ])
    rows = bw.parse_daily_quotes(payload, "twse", "2025-01-02", "src.json")
    assert [r["ticker"] for r in rows] == ["2330", "2317"]
    a, b = rows
    assert a["date"] == D("2025-01-02") and a["market"] == "TWSE"
    assert (a["open"], a["high"], a["low"], a["close"]) == (Decimal("1060"), Decimal("1070"), Decimal("1055"), Decimal("1065"))
    assert a["volume_shares"] == 1000 and a["turnover_twd"] == 1066000 and a["vwap"] == Decimal("1066.0000")
    assert (a["source_file"], a["source_table"], a["source_row"]) == ("src.json", 2, 2)
    # No trade: OHLC and VWAP stay NULL, volume/turnover are the source's zeros.
    assert b["open"] is None and b["close"] is None and b["vwap"] is None and b["volume_shares"] == 0


def test_parse_daily_quotes_tpex_includes_every_quote_table():
    payload = {"stat": "ok", "tables": [
        {"fields": TPEX_FIELDS, "data": [["6488", "GW", "500", "+1", "495", "505", "490", "499", "2,000", "998,000"]]},
        {"fields": TPEX_FIELDS, "data": [["5498", "managed", "10", "0", "10", "10", "10", "10", "100", "1,000"]]},
    ]}
    rows = bw.parse_daily_quotes(payload, "tpex", "2025-01-02", "x")
    assert [(r["ticker"], r["source_table"], r["market"]) for r in rows] == [("6488", 0, "TPEX"), ("5498", 1, "TPEX")]
    # VWAP is turnover / volume, not the source's 均價 column.
    assert rows[0]["vwap"] == Decimal("499.0000") and rows[0]["close"] == Decimal("500")


def write_zip(path: Path, members: dict[str, dict]):
    path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(path, "w") as z:
        for name, payload in members.items():
            z.writestr(name, json.dumps(payload, ensure_ascii=False))


def test_iter_daily_payloads_reads_months_and_supplement(tmp_path):
    raw = tmp_path / "raw"
    write_zip(raw / "twse" / "2026-10.zip", {"twse_2026-10-30.json": {"tag": 1}, "twse_extra.json": {}})
    write_zip(raw / "twse" / "2026-11.zip", {"twse_2026-11-02.json": {"tag": 2}, "twse_2026-11-25.json": {"tag": 3}})
    write_zip(raw / "twse" / "2026-11-supplement.zip", {"twse日行情及指數.json": {"tag": 4}, "twse除權息.json": {}})
    got = list(bw.iter_daily_payloads(raw, "twse", "2026-10-31", "2026-11-26"))
    assert [(d, p["tag"]) for d, _n, _s, p in got] == [("2026-11-02", 2), ("2026-11-25", 3), ("2026-11-26", 4)]
    assert got[0][2].endswith("2026-11.zip::twse_2026-11-02.json")
    assert bw.source_file_basename(got[-1][2]) == "twse日行情及指數.json"


def test_iter_daily_payloads_rejects_two_files_for_one_date(tmp_path):
    raw = tmp_path / "raw"
    write_zip(raw / "tpex" / "2026-11.zip", {"tpex_2026-11-26.json": {}})
    write_zip(raw / "tpex" / "2026-11-supplement.zip", {"tpex日行情.json": {}})
    with pytest.raises(ValueError):
        list(bw.iter_daily_payloads(raw, "tpex", "2026-11-01", "2026-11-26"))


def test_build_daily_prices_counts_rows_per_day(tmp_path):
    raw = tmp_path / "raw"
    row = ["2330", "TSMC", "1,000", "5", "1,066,000", "1,060.00", "1,070.00", "1,055.00", "1,065.00"]
    write_zip(raw / "twse" / "2025-01.zip", {"twse_2025-01-02.json": twse_payload([row]),
                                              "twse_2025-01-03.json": {"stat": "no data"}})
    write_zip(raw / "tpex" / "2025-01.zip", {"tpex_2025-01-02.json": {"tables": []}})
    rows, stats = bw.build_daily_prices(raw, "2025-01-01", "2025-01-31")
    assert len(rows) == 1
    assert stats["rows_per_day"] == {"TWSE": {"2025-01-02": 1, "2025-01-03": 0}, "TPEX": {"2025-01-02": 0}}


def test_filter_ordinary_membership():
    rows = [{"market": "TWSE", "ticker": "2330", "date": D("2025-01-02")},
            {"market": "TWSE", "ticker": "6589", "date": D("2025-07-18")},   # before TWSE listing
            {"market": "TWSE", "ticker": "6589", "date": D("2025-07-21")},
            {"market": "TPEX", "ticker": "6589", "date": D("2025-07-18")},   # never in securities
            {"market": "TWSE", "ticker": "1111", "date": D("2026-03-01")}]   # on delisting date
    membership = {("TWSE", "2330"): (D("1994-09-05"), None), ("TWSE", "6589"): (D("2025-07-21"), None),
                  ("TWSE", "1111"): (D("2000-01-01"), D("2026-03-01"))}
    kept, rep = bw.filter_ordinary_membership(rows, membership)
    assert [(r["ticker"], str(r["date"])) for r in kept] == [("2330", "2025-01-02"), ("6589", "2025-07-21")]
    assert rep["rows_dropped_not_in_securities"] == 1 and rep["dropped_pairs_not_in_securities"] == ["TPEX:6589"]
    assert rep["rows_dropped_outside_membership_interval"] == 2


# ---------------------------------------------------------------------------
# Indices and calendar
# ---------------------------------------------------------------------------


def test_taiex_close_from_mi_index():
    assert bw.taiex_close_from_mi_index(twse_payload([])) == ("22,832.06", 2)
    assert bw.taiex_close_from_mi_index({"stat": "很抱歉，沒有符合條件的資料!"}) is None


def test_index_accumulator_enrich_and_conflicts():
    acc = bw.IndexAccumulator("2025-01-01", "2025-12-31")
    acc.add("TWSE", "TWSE:TAIEX", "2025-01-02", [None, None, None, "22,832.06"], "a", 2)
    acc.add("TWSE", "TWSE:TAIEX", "2025-01-02", [1, 2, 3, "22832.07"], "b", 9)               # ignored, conflict
    acc.add("TWSE", "TWSE:TAIEX", "2025-01-02", ["1", "2", "0.5", "22,832.06"], "c", 5, enrich=True)
    acc.add("TWSE", "TWSE:TAIEX", "2024-12-31", [None, None, None, "1"], "a", 1)              # out of range
    acc.add("TPEX", "TPEX:OTC", "2025-01-02", [None, None, None, "--"], "d", 3)
    rows = acc.table_rows()
    assert len(rows) == 2
    otc, taiex = rows[0], rows[1]
    assert taiex["source_file"] == "c" and taiex["open"] == Decimal("1.0000") and taiex["close"] == Decimal("22832.0600")
    assert taiex["price_validation_status"] == "passed_available_price_checks"
    assert otc["close"] is None and otc["price_validation_status"] == "source_close_missing"
    assert all(r["published_at"] is None and r["point_in_time_ready"] is False
               and r["publication_time_status"] == "missing_not_verified" for r in rows)
    assert [c["new"] for c in acc.conflicts] == ["22832.0700"]


def test_build_calendar_requires_schedule_and_observation_to_agree():
    holidays = {"TWSE": {"2025-01-03"}, "TPEX": set(), "US": set()}
    observed = {"TWSE": {"2025-01-02"}, "TPEX": {"2025-01-02", "2025-01-03"}, "US": {"2025-01-02"}}
    cal, diff = bw.build_calendar(holidays, observed, "2025-01-02", "2025-01-04")
    state = {(r["market"], str(r["date"])): r["is_trading_day"] for r in cal}
    assert state[("TWSE", "2025-01-02")] is True and state[("TWSE", "2025-01-03")] is False
    assert state[("TWSE", "2025-01-04")] is False                      # Saturday
    assert state[("US", "2025-01-03")] is None                         # scheduled but not observed
    assert diff == [{"market": "US", "date": "2025-01-03", "scheduled": True, "observed": False}]
    tw = next(r for r in cal if r["market"] == "TWSE" and r["is_trading_day"])
    assert tw["session_close_at"] == "2025-01-02T13:30:00+08:00"
    us = next(r for r in cal if r["market"] == "US" and r["is_trading_day"])
    assert us["session_close_at"] == "2025-01-02T16:00:00-05:00"


def test_compare_by_key_counts_and_maps_source_files():
    built = [{"k": 1, "v": 1, "source_file": "/drive/2025-01.zip::twse_2025-01-02.json"},
             {"k": 2, "v": 2, "source_file": "x"}]
    delivered = [{"k": 1, "v": 1, "source_file": "/old/raw/twse_2025-01-02.json"},
                 {"k": 2, "v": 3, "source_file": "/elsewhere/x"},
                 {"k": 3, "v": 3, "source_file": "y"}]
    rep = bw.compare_by_key(built, delivered, ["k"], ["v", "source_file"])
    assert rep["rows_compared"] == 2 and rep["only_built"] == 0 and rep["only_delivered"] == 1
    assert rep["mismatches_per_column"] == {"v": 1, "source_file": 0}


# ---------------------------------------------------------------------------
# Overlap with the delivered tables (needs the external drive)
# ---------------------------------------------------------------------------
RAW_ROOT = bw.MARKET_DATA_ROOT / "raw"
needs_drive = pytest.mark.skipif(
    not RAW_ROOT.exists() or not (bw.DELIVERY_DIR / "daily_prices.parquet").exists(),
    reason="external drive /Volumes/Creator Pro/market-data or delivered tables not available")


@needs_drive
def test_overlap_with_delivered_tables_is_exact():
    start, end = "2025-11-26", "2026-01-31"
    built = bw.build_all(RAW_ROOT, bw.ORIGINAL_DIR, bw.DELIVERY_DIR / "securities.parquet", start, end)

    prices = bw.compare_by_key(
        built["prices"], bw.read_delivered("daily_prices.parquet", start, end, bw.DELIVERY_DIR),
        ["market", "ticker", "date"], [c for c in bw.DAILY_PRICES_SCHEMA.names if c not in ("market", "ticker", "date")])
    assert prices["rows_compared"] > 40_000
    assert prices["only_built"] == 0 and prices["only_delivered"] == 0
    assert all(v == 0 for v in prices["mismatches_per_column"].values()), prices["mismatch_examples"]
    assert built["report"]["membership_filter"]["rows_kept"] == built["report"]["membership_filter"]["rows_in"]

    calendar = bw.compare_by_key(
        built["calendar"], bw.read_delivered("trading_calendar.parquet", start, end, bw.DELIVERY_DIR),
        ["market", "date"], ["is_trading_day", "session_close_at", "source_file", "validation_status"])
    assert calendar["only_built"] == 0 and calendar["only_delivered"] == 0
    assert all(v == 0 for v in calendar["mismatches_per_column"].values()), calendar["mismatch_examples"]

    if not (bw.ORIGINAL_DIR / "櫃買大盤日開高低收.csv").exists():
        pytest.skip("TPEX:OTC source folder not available; prices and calendar checked")
    indices = bw.compare_by_key(
        built["indices"],
        bw.read_delivered("market_indices.parquet", start, end, bw.DELIVERY_DIR, bw.TW_INDEX_CODES + bw.US_INDEX_CODES),
        ["index_code", "date"], [c for c in bw.MARKET_INDICES_SCHEMA.names if c not in ("index_code", "date")])
    assert indices["only_built"] == 0 and indices["only_delivered"] == 0
    assert all(v == 0 for v in indices["mismatches_per_column"].values()), indices["mismatch_examples"]
    # The MI_INDEX TAIEX close (the only TAIEX source before 2025-11) agrees with the delivered close.
    assert built["report"]["index"]["conflicting_source_closes"] == []
