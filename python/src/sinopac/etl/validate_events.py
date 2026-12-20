#!/usr/bin/env python3
"""Validate, deduplicate, and normalize the event-related delivery tables.

Covers three parquet tables from the Google-Drive "known-gaps-preserved"
market-data delivery (see data/raw/market-data/README.txt):

    - material_events.parquet   (pk: event_id)
    - trading_status.parquet    (pk: date, market, ticker)
    - corporate_actions.parquet (pk: event_id)

Hard rules enforced by this script (per README + task instructions):
    - Never fabricate missing values. NULL stays NULL (never filled with 0/False).
    - Never assume "no record" means "no event".
    - Never rewrite amount/ratio columns as float; the original pyarrow schema
      (including decimal128(24,12) for corporate_actions money/ratio columns and
      tz-aware timestamps for material_events) is preserved byte-for-byte on
      write-out. The ONLY row-level mutation allowed is dropping rows that are
      *exact duplicates of an existing primary key* (and those are logged, not
      silently discarded).
    - data/raw/ is read-only; all outputs go to data/normalized/ and
      data/metadata/.

Usage:
    python -m sinopac.etl.validate_events

Outputs:
    data/normalized/material_events.parquet
    data/normalized/trading_status.parquet
    data/normalized/corporate_actions.parquet
    data/metadata/quality_report_events.json
    data/metadata/conflicts_events.json
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

import datetime as dt
import decimal
import json
from pathlib import Path
from typing import Any

import duckdb
import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

RAW_DIR = REPO_ROOT / "data" / "raw" / "market-data"
NORMALIZED_DIR = REPO_ROOT / "data" / "normalized"
METADATA_DIR = REPO_ROOT / "data" / "metadata"

QUALITY_REPORT_PATH = METADATA_DIR / "quality_report_events.json"
CONFLICTS_PATH = METADATA_DIR / "conflicts_events.json"

EXPECTED_TRADING_STATUS_ROWS = 484_000
EXPECTED_MATERIAL_EVENTS_ROWS = 88_590
EXPECTED_CORPORATE_ACTIONS_ROWS = 1_746

# README-stated baseline distribution for can_buy_baseline / can_sell_baseline.
EXPECTED_BASELINE_TRUE = 458_372
EXPECTED_BASELINE_FALSE = 10_324
EXPECTED_BASELINE_NULL = 15_304

# Known NULL retained-on-purpose cells called out in README section 4/81/82.
KNOWN_NULL_DISPOSITION_CASES = [
    {"ticker": "4169", "market": "TWSE", "date": "2026-07-27"},
    {"ticker": "6182", "market": "TPEX", "date": "2026-08-10"},
]


def _json_default(obj: Any) -> Any:
    """JSON encoder fallback for pyarrow/pandas/decimal/date types."""
    if isinstance(obj, decimal.Decimal):
        return str(obj)
    if isinstance(obj, (dt.date, dt.datetime)):
        return obj.isoformat()
    if isinstance(obj, (np.integer,)):
        return int(obj)
    if isinstance(obj, (np.floating,)):
        return float(obj)
    if isinstance(obj, np.bool_):
        return bool(obj)
    if obj is pd.NA or (isinstance(obj, float) and pd.isna(obj)):
        return None
    if isinstance(obj, pa.Scalar):
        return obj.as_py()
    return str(obj)


def _value_counts_json(series: pd.Series) -> dict:
    """pandas value_counts(dropna=False) -> plain JSON-safe dict with 'null' key."""
    counts = series.value_counts(dropna=False)
    out = {}
    for key, value in counts.items():
        if key is None or (isinstance(key, float) and pd.isna(key)) or key is pd.NA:
            out["null"] = int(value)
        else:
            out[str(key)] = int(value)
    return out


def dedupe_by_primary_key(
    table: pa.Table, key_cols: list[str], table_name: str
) -> tuple[pa.Table, dict, list[dict]]:
    """Drop rows that are exact duplicates of an earlier row's primary key.

    Returns (deduped_table, summary_dict, conflict_rows_for_log).

    The *first* occurrence (in on-disk row order) of each primary-key value is
    kept; any later rows sharing the same key are dropped from the normalized
    output but are fully recorded (both the kept row and the dropped rows) in
    the conflict log so nothing disappears silently. Non-key column values are
    NOT compared or reconciled -- if duplicate keys ever appear with differing
    payloads, that is a data-quality fact to report, not something this script
    resolves by merging/averaging.
    """
    n = table.num_rows
    key_table = table.select(key_cols)
    key_df = key_table.to_pandas()

    involved_in_dup = key_df.duplicated(subset=key_cols, keep=False)
    is_non_first_dup = key_df.duplicated(subset=key_cols, keep="first")
    keep_mask = ~is_non_first_dup

    n_dup_groups_rows = int(involved_in_dup.sum())
    n_dropped = int(is_non_first_dup.sum())

    summary = {
        "primary_key": key_cols,
        "row_count_raw": n,
        "rows_involved_in_duplicate_groups": n_dup_groups_rows,
        "rows_dropped_as_exact_duplicate_key": n_dropped,
        "row_count_after_dedup": n - n_dropped,
    }

    conflict_rows: list[dict] = []
    if n_dup_groups_rows > 0:
        dup_positions = np.nonzero(involved_in_dup.to_numpy())[0]
        dup_rows_table = table.take(pa.array(dup_positions, type=pa.int64()))
        dup_rows = dup_rows_table.to_pylist()
        dropped_flags = is_non_first_dup.to_numpy()[dup_positions]
        for pos, row, dropped in zip(dup_positions, dup_rows, dropped_flags):
            conflict_rows.append(
                {
                    "table": table_name,
                    "original_row_index": int(pos),
                    "primary_key": {k: row.get(k) for k in key_cols},
                    "action": "dropped_exact_duplicate_key" if dropped else "kept_first_occurrence",
                    "row": row,
                }
            )

    keep_positions = np.nonzero(keep_mask.to_numpy())[0]
    deduped_table = table.take(pa.array(keep_positions, type=pa.int64()))

    assert deduped_table.schema.equals(table.schema), (
        f"{table_name}: schema drifted during dedup take() -- aborting to avoid "
        "silent type loss"
    )

    return deduped_table, summary, conflict_rows


def validate_material_events(con: duckdb.DuckDBPyConnection) -> tuple[pa.Table, dict, list[dict]]:
    path = RAW_DIR / "material_events.parquet"
    table = pq.read_table(path)

    deduped, dedup_summary, conflicts = dedupe_by_primary_key(table, ["event_id"], "material_events")

    df = con.execute(
        f"""
        select event_type, classification_status, market, announced_at, agent_visible_event
        from read_parquet('{path.as_posix()}')
        """
    ).fetchdf()

    report = {
        "row_count_raw": table.num_rows,
        "expected_row_count": EXPECTED_MATERIAL_EVENTS_ROWS,
        "row_count_matches_expected": table.num_rows == EXPECTED_MATERIAL_EVENTS_ROWS,
        "dedup": dedup_summary,
        "event_type_distribution": _value_counts_json(df["event_type"]),
        "classification_status_distribution": _value_counts_json(df["classification_status"]),
        "market_null_count": int(df["market"].isna().sum()),
        "market_null_count_expected_approx": 387,
        "announced_at_null_count": int(df["announced_at"].isna().sum()),
        "agent_visible_event_distribution": _value_counts_json(df["agent_visible_event"]),
        "limitations": [
            "agent_visible_event is only one filter among several candidate-selection "
            "signals; using these events for an Agent decision still requires "
            "announced_at <= decision_at. This script does NOT apply that "
            "point-in-time filter -- it only reports counts. Any downstream "
            "consumer MUST apply the announced_at <= decision_at cutoff itself "
            "and must not feed full article text to an Agent unfiltered.",
            "387 rows have market = NULL because the original source market could "
            "not be determined; this is a known, intentional gap (not a bug) and "
            "must remain NULL, not be guessed/backfilled.",
            "A missing/absent event record in this table must NOT be interpreted "
            "as proof that no material event occurred for that ticker/date.",
        ],
    }
    return deduped, report, conflicts


def validate_trading_status(con: duckdb.DuckDBPyConnection) -> tuple[pa.Table, dict, list[dict]]:
    path = RAW_DIR / "trading_status.parquet"
    table = pq.read_table(path)

    deduped, dedup_summary, conflicts = dedupe_by_primary_key(
        table, ["date", "market", "ticker"], "trading_status"
    )

    src = f"read_parquet('{path.as_posix()}')"

    def dist(col: str) -> dict:
        df = con.execute(f"select {col}, count(*) as c from {src} group by 1").fetchdf()
        out = {}
        for _, row in df.iterrows():
            key = row[col]
            out["null" if pd.isna(key) else str(bool(key))] = int(row["c"])
        return out

    can_buy_dist = dist("can_buy")
    can_sell_dist = dist("can_sell")
    baseline_buy_dist = dist("can_buy_baseline")
    baseline_sell_dist = dist("can_sell_baseline")

    baseline_matches_readme = (
        baseline_buy_dist.get("True") == EXPECTED_BASELINE_TRUE
        and baseline_buy_dist.get("False") == EXPECTED_BASELINE_FALSE
        and baseline_buy_dist.get("null") == EXPECTED_BASELINE_NULL
        and baseline_sell_dist.get("True") == EXPECTED_BASELINE_TRUE
        and baseline_sell_dist.get("False") == EXPECTED_BASELINE_FALSE
        and baseline_sell_dist.get("null") == EXPECTED_BASELINE_NULL
    )

    contradictions = {
        "is_suspended_true_and_can_buy_true": con.execute(
            f"select count(*) from {src} where is_suspended = True and can_buy = True"
        ).fetchone()[0],
        "is_suspended_true_and_can_sell_true": con.execute(
            f"select count(*) from {src} where is_suspended = True and can_sell = True"
        ).fetchone()[0],
        "is_listed_false_and_can_buy_true": con.execute(
            f"select count(*) from {src} where is_listed = False and can_buy = True"
        ).fetchone()[0],
        "is_listed_false_and_can_sell_true": con.execute(
            f"select count(*) from {src} where is_listed = False and can_sell = True"
        ).fetchone()[0],
    }
    any_contradiction = any(v > 0 for v in contradictions.values())

    known_null_checks = []
    for case in KNOWN_NULL_DISPOSITION_CASES:
        row = con.execute(
            f"""
            select is_disposition, can_buy, can_sell
            from {src}
            where ticker = ? and market = ? and date = ?
            """,
            [case["ticker"], case["market"], case["date"]],
        ).fetchdf()
        if row.empty:
            status = "row_not_found"
            detail = {}
        else:
            r = row.iloc[0]
            is_null = pd.isna(r["is_disposition"]) and pd.isna(r["can_buy"]) and pd.isna(r["can_sell"])
            status = "ok_null_as_expected" if is_null else "unexpected_non_null_value"
            detail = {
                "is_disposition": None if pd.isna(r["is_disposition"]) else bool(r["is_disposition"]),
                "can_buy": None if pd.isna(r["can_buy"]) else bool(r["can_buy"]),
                "can_sell": None if pd.isna(r["can_sell"]) else bool(r["can_sell"]),
            }
        known_null_checks.append({**case, "status": status, **detail})

    report = {
        "row_count_raw": table.num_rows,
        "expected_row_count": EXPECTED_TRADING_STATUS_ROWS,
        "row_count_matches_expected": table.num_rows == EXPECTED_TRADING_STATUS_ROWS,
        "expected_shape_note": "2,000 (market,ticker) combinations x 242 TW trading days",
        "dedup": dedup_summary,
        "can_buy_distribution": can_buy_dist,
        "can_sell_distribution": can_sell_dist,
        "can_buy_baseline_distribution": baseline_buy_dist,
        "can_sell_baseline_distribution": baseline_sell_dist,
        "baseline_expected": {
            "True": EXPECTED_BASELINE_TRUE,
            "False": EXPECTED_BASELINE_FALSE,
            "null": EXPECTED_BASELINE_NULL,
        },
        "baseline_matches_readme": baseline_matches_readme,
        "logic_contradictions": contradictions,
        "logic_contradictions_found": any_contradiction,
        "known_null_disposition_cases_checked": known_null_checks,
        "limitations": [
            "can_buy/can_sell NULL must NOT be treated as 'tradable'. Only an "
            "explicit False means confirmed not-tradable; NULL means unverified.",
            "Disposition (is_disposition) and attention (is_attention) stocks are "
            "NOT automatically blocked from trading -- they are subject to "
            "matching-rule and prepayment/collateral conditions captured in "
            "execution_rule, not to a blanket can_buy=False.",
            "4169 (2026-07-27) and 6182 (2026-08-10) intentionally retain NULL "
            "disposition/eligibility status due to unresolved official "
            "deadline/overlap discrepancies; this is a documented known gap, not "
            "a processing error.",
            "can_buy_baseline/can_sell_baseline encode an observed-trading "
            "after-the-fact simulation assumption (eligibility_basis = "
            "observed_trading_baseline_assumption). They are NOT an official "
            "per-account trading permission and must be reported separately from "
            "strict-mode (can_buy/can_sell) results, never blended together.",
        ],
    }
    return deduped, report, conflicts


def validate_corporate_actions(con: duckdb.DuckDBPyConnection) -> tuple[pa.Table, dict, list[dict]]:
    path = RAW_DIR / "corporate_actions.parquet"
    table = pq.read_table(path)

    deduped, dedup_summary, conflicts = dedupe_by_primary_key(table, ["event_id"], "corporate_actions")

    src = f"read_parquet('{path.as_posix()}')"
    df = con.execute(
        f"select action_type, quality_status, market, ticker, ex_date from {src}"
    ).fetchdf()

    dup_natural_key = con.execute(
        f"""
        select market, ticker, ex_date, action_type, count(*) as c
        from {src}
        group by 1, 2, 3, 4
        having count(*) > 1
        """
    ).fetchdf()

    report = {
        "row_count_raw": table.num_rows,
        "expected_row_count": EXPECTED_CORPORATE_ACTIONS_ROWS,
        "row_count_matches_expected": table.num_rows == EXPECTED_CORPORATE_ACTIONS_ROWS,
        "dedup": dedup_summary,
        "action_type_distribution": _value_counts_json(df["action_type"]),
        "quality_status_distribution": _value_counts_json(df["quality_status"]),
        "duplicate_market_ticker_exdate_actiontype_groups": int(len(dup_natural_key)),
        "duplicate_market_ticker_exdate_actiontype_detail": dup_natural_key.to_dict(orient="records"),
        "limitations": [
            "cash_dividend_per_share and stock_dividend_ratio are decimal128(24,12) "
            "in the source and are preserved as decimal128(24,12) in the "
            "normalized output -- never cast to float, to avoid precision loss "
            "on ratio/amount fields.",
            "Cash and stock dividend events for the same (market, ticker, "
            "ex_date) have already been merged into a single corporate action "
            "upstream; this script only verifies that no such duplicate natural "
            "key remains, it does not re-merge or re-aggregate any rows.",
            "3152's capital-reduction refund date and other individually unknown "
            "fields remain NULL by design and are not inferred from unrelated "
            "dates (e.g. not backfilled from the new-listing date).",
        ],
    }
    return deduped, report, conflicts


def main() -> None:
    NORMALIZED_DIR.mkdir(parents=True, exist_ok=True)
    METADATA_DIR.mkdir(parents=True, exist_ok=True)

    con = duckdb.connect()

    me_table, me_report, me_conflicts = validate_material_events(con)
    ts_table, ts_report, ts_conflicts = validate_trading_status(con)
    ca_table, ca_report, ca_conflicts = validate_corporate_actions(con)

    # Write normalized outputs with the exact original pyarrow schema.
    pq.write_table(me_table, NORMALIZED_DIR / "material_events.parquet")
    pq.write_table(ts_table, NORMALIZED_DIR / "trading_status.parquet")
    pq.write_table(ca_table, NORMALIZED_DIR / "corporate_actions.parquet")

    quality_report = {
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "source_dir": str(RAW_DIR.relative_to(REPO_ROOT)),
        "output_dir": str(NORMALIZED_DIR.relative_to(REPO_ROOT)),
        "readme_reference": str((RAW_DIR / "README.txt").relative_to(REPO_ROOT)),
        "global_rules_enforced": [
            "No NULL was filled with 0/False/any sentinel value.",
            "No amount/ratio/decimal column was rewritten as float; original "
            "pyarrow schema is preserved byte-for-byte on write-out.",
            "Only exact-duplicate-primary-key rows were removed; no other row "
            "mutation occurred.",
            "data/raw/ was never written to.",
        ],
        "tables": {
            "material_events": me_report,
            "trading_status": ts_report,
            "corporate_actions": ca_report,
        },
    }

    QUALITY_REPORT_PATH.write_text(
        json.dumps(quality_report, indent=2, ensure_ascii=False, default=_json_default),
        encoding="utf-8",
    )

    all_conflicts = me_conflicts + ts_conflicts + ca_conflicts
    conflicts_doc = {
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "total_conflicting_rows": len(all_conflicts),
        "note": (
            "Each entry is a row that shared a primary key with another row in "
            "the same table. 'action' indicates whether this specific row was "
            "kept (first occurrence in on-disk order) or dropped from the "
            "normalized output. No column values were merged/averaged/guessed."
        ),
        "conflicts": all_conflicts,
    }
    CONFLICTS_PATH.write_text(
        json.dumps(conflicts_doc, indent=2, ensure_ascii=False, default=_json_default),
        encoding="utf-8",
    )

    print(f"material_events : raw={me_report['row_count_raw']:>7}  -> normalized={me_table.num_rows:>7}  dropped_dupes={me_report['dedup']['rows_dropped_as_exact_duplicate_key']}")
    print(f"trading_status  : raw={ts_report['row_count_raw']:>7}  -> normalized={ts_table.num_rows:>7}  dropped_dupes={ts_report['dedup']['rows_dropped_as_exact_duplicate_key']}")
    print(f"corporate_actions: raw={ca_report['row_count_raw']:>7} -> normalized={ca_table.num_rows:>7}  dropped_dupes={ca_report['dedup']['rows_dropped_as_exact_duplicate_key']}")
    print(f"logic_contradictions_found (trading_status): {ts_report['logic_contradictions_found']}")
    print(f"quality report -> {QUALITY_REPORT_PATH.relative_to(REPO_ROOT)}")
    print(f"conflicts log  -> {CONFLICTS_PATH.relative_to(REPO_ROOT)} (total_conflicting_rows={len(all_conflicts)})")


if __name__ == "__main__":
    main()
