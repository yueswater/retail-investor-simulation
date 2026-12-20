"""
validate_reference.py
======================

Phase 1 data-quality validation + de-duplication for three reference tables
delivered in data/raw/market-data/:

    securities.parquet        (historical common-stock master)
    trading_calendar.parquet  (TWSE / TPEX / US trading-day calendar)
    data_manifest.parquet     (source traceability table)

This script is READ-ONLY with respect to data/raw/ — it never writes there.
It only:
  1. Reads the three raw parquet files with pyarrow (schema preserved as-is).
  2. Runs structural / logical validation checks described in the delivery
     README (data/raw/market-data/README.txt).
  3. Removes rows that are *fully duplicate* on the table's primary key
     (same PK, and for data_manifest the same full row) -- it NEVER fills
     NULLs, NEVER casts amount/decimal columns to float, and NEVER drops a
     row just because a non-key field looks odd.
  4. Writes the deduplicated tables to data/normalized/ using the exact
     pyarrow schema of the source file (via Table.take(), not a
     pandas round-trip) so column types are preserved bit-for-bit.
  5. Writes a structured quality report to
     data/metadata/quality_report_reference.json
  6. Writes any duplicate-PK conflict rows (full row content, not just the
     key) to data/metadata/conflicts_reference.json

Re-running this script is safe/idempotent: it always reads from data/raw/
and overwrites its own outputs under data/normalized/ and data/metadata/.
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

import json
from datetime import date, datetime
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pandas as pd

# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------

PROJECT_ROOT = REPO_ROOT
RAW_DIR = PROJECT_ROOT / "data" / "raw" / "market-data"
NORMALIZED_DIR = PROJECT_ROOT / "data" / "normalized"
METADATA_DIR = PROJECT_ROOT / "data" / "metadata"

QUALITY_REPORT_PATH = METADATA_DIR / "quality_report_reference.json"
CONFLICTS_PATH = METADATA_DIR / "conflicts_reference.json"

TABLES = ["securities", "trading_calendar", "data_manifest"]


# ---------------------------------------------------------------------------
# JSON helpers (dates / NaT / numpy scalars are not natively serializable)
# ---------------------------------------------------------------------------

def _json_default(obj: Any) -> Any:
    if isinstance(obj, (pd.Timestamp, datetime, date)):
        if pd.isna(obj):
            return None
        return obj.isoformat()
    if isinstance(obj, float) and pd.isna(obj):
        return None
    if hasattr(obj, "item"):  # numpy scalar
        try:
            return obj.item()
        except Exception:
            pass
    return str(obj)


def _clean_record(record: dict) -> dict:
    """Turn a pandas record dict into a JSON-safe dict, preserving NULLs as None."""
    out = {}
    for k, v in record.items():
        if isinstance(v, (pd.Timestamp, datetime, date)):
            out[k] = None if pd.isna(v) else v.isoformat()
        elif v is pd.NaT:
            out[k] = None
        elif isinstance(v, float) and pd.isna(v):
            out[k] = None
        elif v is None:
            out[k] = None
        else:
            out[k] = v
    return out


def _value_counts_dict(series: pd.Series) -> dict:
    vc = series.value_counts(dropna=False)
    result = {}
    for k, v in vc.items():
        key = "<NULL>" if (k is None or (isinstance(k, float) and pd.isna(k))) else str(k)
        result[key] = int(v)
    return result


# ---------------------------------------------------------------------------
# Generic duplicate-PK detection + dedup (schema-preserving)
# ---------------------------------------------------------------------------

def dedup_on_pk(table: pa.Table, pk_cols: list[str]) -> tuple[pa.Table, list[dict], dict]:
    """
    Identify rows whose primary key (pk_cols) is duplicated.

    Returns:
        kept_table: pa.Table with only the FIRST row of each PK value kept
                     (schema-identical to input, built via Table.take()).
        conflict_records: full-row dicts (JSON-safe) for every row that
                     belongs to a duplicated-PK group (including the one
                     that was kept), so nothing is silently discarded from
                     the audit trail.
        summary: dict with duplicate_pk_count / dropped_row_count etc.
    """
    df = table.to_pandas()
    dup_mask_any = df.duplicated(subset=pk_cols, keep=False)
    dup_groups = df[dup_mask_any]

    conflict_records: list[dict] = []
    if not dup_groups.empty:
        # group by PK so each conflict entry carries all rows sharing that PK
        for pk_values, group in dup_groups.groupby(pk_cols, dropna=False):
            pk_dict = dict(zip(pk_cols, pk_values if isinstance(pk_values, tuple) else (pk_values,)))
            rows = [_clean_record(r) for r in group.to_dict(orient="records")]
            is_exact_duplicate = group.drop_duplicates().shape[0] == 1
            conflict_records.append(
                {
                    "primary_key": _clean_record(pk_dict),
                    "row_count": int(len(group)),
                    "exact_duplicate": bool(is_exact_duplicate),
                    "rows": rows,
                }
            )

    # Keep first occurrence per PK (original row order preserved), drop the rest.
    keep_mask = ~df.duplicated(subset=pk_cols, keep="first")
    keep_indices = df.index[keep_mask].to_numpy()
    kept_table = table.take(pa.array(keep_indices))

    summary = {
        "duplicate_pk_groups": len(conflict_records),
        "rows_in_duplicate_pk_groups": int(dup_mask_any.sum()),
        "rows_dropped": int(len(df) - len(keep_indices)),
    }
    return kept_table, conflict_records, summary


# ---------------------------------------------------------------------------
# Table-specific validation
# ---------------------------------------------------------------------------

def validate_securities(table: pa.Table) -> dict:
    df = table.to_pandas()
    for col in ("listed_date", "delisted_date", "valid_from", "valid_to"):
        df[col] = pd.to_datetime(df[col])

    pk_cols = ["market", "ticker", "valid_from"]
    kept_table, conflicts, dedup_summary = dedup_on_pk(table, pk_cols)

    null_counts = {c: int(df[c].isna().sum()) for c in df.columns}

    # valid_to < valid_from -> logic error
    logic_errors = df[df["valid_to"].notna() & (df["valid_to"] < df["valid_from"])]

    # Interval overlap check per (market, ticker), treating valid_to as the
    # exclusive end of the version's validity window (the next version's
    # valid_from legitimately equals the previous version's valid_to -- this
    # is the normal "name changed on this date" boundary, NOT an overlap).
    strict_overlaps = []
    adjacent_boundaries = 0
    for (m, t), g in df.groupby(["market", "ticker"]):
        g = g.sort_values("valid_from").reset_index()
        for i in range(len(g) - 1):
            cur_end = g.loc[i, "valid_to"]
            nxt_start = g.loc[i + 1, "valid_from"]
            if pd.isna(cur_end) or cur_end > nxt_start:
                strict_overlaps.append(
                    {"market": m, "ticker": t,
                     "row_a_valid_to": _json_default(cur_end),
                     "row_b_valid_from": _json_default(nxt_start)}
                )
            elif cur_end == nxt_start:
                adjacent_boundaries += 1

    report = {
        "table": "securities",
        "row_count_raw": table.num_rows,
        "row_count_normalized": kept_table.num_rows,
        "primary_key": pk_cols,
        "primary_key_unique": dedup_summary["duplicate_pk_groups"] == 0,
        "dedup": dedup_summary,
        "null_counts": null_counts,
        "security_type_distribution": _value_counts_dict(df["security_type"]),
        "market_distribution": _value_counts_dict(df["market"]),
        "name_validation_status_distribution": _value_counts_dict(df["name_validation_status"]),
        "valid_to_before_valid_from_count": int(len(logic_errors)),
        "valid_to_before_valid_from_rows": [_clean_record(r) for r in logic_errors.to_dict(orient="records")],
        "interval_overlap_errors_count": len(strict_overlaps),
        "interval_overlap_errors": strict_overlaps,
        "adjacent_version_boundary_count": adjacent_boundaries,
        "notes": [
            "adjacent_version_boundary_count counts (market,ticker) pairs where one "
            "version's valid_to exactly equals the next version's valid_from -- this "
            "is the expected half-open-interval versioning boundary (e.g. a name "
            "change taking effect on that date), not a data error.",
            "6 rows have NULL name per README (3x null_before_first_observation, "
            "3x null_source_conflict) -- these NULLs must NOT be backfilled.",
        ],
    }
    return report, kept_table, conflicts


def validate_trading_calendar(table: pa.Table) -> dict:
    df = table.to_pandas()
    df["date"] = pd.to_datetime(df["date"])

    pk_cols = ["market", "date"]
    kept_table, conflicts, dedup_summary = dedup_on_pk(table, pk_cols)

    null_counts = {c: int(df[c].isna().sum()) for c in df.columns}

    anomaly = df[(df["is_trading_day"] == True) & (df["session_close_at"].isna())]  # noqa: E712

    coverage = {}
    for market, g in df.groupby("market"):
        coverage[market] = {
            "min_date": _json_default(g["date"].min()),
            "max_date": _json_default(g["date"].max()),
            "row_count": int(len(g)),
            "trading_day_true_count": int((g["is_trading_day"] == True).sum()),  # noqa: E712
            "trading_day_false_count": int((g["is_trading_day"] == False).sum()),  # noqa: E712
        }

    report = {
        "table": "trading_calendar",
        "row_count_raw": table.num_rows,
        "row_count_normalized": kept_table.num_rows,
        "primary_key": pk_cols,
        "primary_key_unique": dedup_summary["duplicate_pk_groups"] == 0,
        "dedup": dedup_summary,
        "null_counts": null_counts,
        "is_trading_day_true_but_session_close_at_null_count": int(len(anomaly)),
        "is_trading_day_true_but_session_close_at_null_rows": [
            _clean_record(r) for r in anomaly.to_dict(orient="records")
        ],
        "date_coverage_by_market": coverage,
        "validation_status_distribution": _value_counts_dict(df["validation_status"]),
        "source_file_distribution": _value_counts_dict(df["source_file"]),
        "notes": [
            "session_close_at is NULL on non-trading days by design; the check above "
            "only flags the anomalous case where is_trading_day=True AND "
            "session_close_at is NULL.",
        ],
    }
    return report, kept_table, conflicts


def validate_data_manifest(table: pa.Table) -> dict:
    df = table.to_pandas()

    # NOTE: `dataset` is a catalog/category label, not a primary key -- the
    # README explains the manifest intentionally repeats a label like
    # "official_raw" across many archived source files. Treating `dataset`
    # as a PK and dropping rows on it would destroy legitimate distinct
    # provenance entries. The only safe, lossless "duplicate row" criterion
    # here is a FULL row equality (every column identical) -- genuine
    # accidental double-copy. We detect and (if present) dedup on that,
    # while still reporting the non-unique `dataset` distribution as a
    # validation finding per the spec.
    pk_cols = list(df.columns)  # full-row equality
    kept_table, conflicts, dedup_summary = dedup_on_pk(table, pk_cols)

    null_counts = {c: int(df[c].isna().sum()) for c in df.columns}

    dataset_counts = df["dataset"].value_counts(dropna=False)
    duplicated_dataset_labels = {
        ("<NULL>" if pd.isna(k) else str(k)): int(v)
        for k, v in dataset_counts.items()
        if v > 1
    }

    sha256_null_rows = df[df["sha256"].isna()]

    report = {
        "table": "data_manifest",
        "row_count_raw": table.num_rows,
        "row_count_normalized": kept_table.num_rows,
        "primary_key": "full_row_equality (dataset is NOT a unique key by design -- see notes)",
        "dedup": dedup_summary,
        "null_counts": null_counts,
        "duplicate_dataset_label_count": len(duplicated_dataset_labels),
        "duplicate_dataset_labels": duplicated_dataset_labels,
        "validation_status_distribution": _value_counts_dict(df["validation_status"]),
        "sha256_null_count": int(len(sha256_null_rows)),
        "sha256_null_rows": [_clean_record(r) for r in sha256_null_rows.to_dict(orient="records")],
        "sha256_duplicate_count": int(df["sha256"].duplicated(keep=False).sum()),
        "source_file_unique": bool(not df["source_file"].duplicated().any()),
        "notes": [
            "`dataset` repeats by design (e.g. 'official_raw' appears for every "
            "archived source file in that category) -- this is NOT treated as a "
            "duplicate-row defect. `source_file` is unique across all 90 rows and "
            "is the more reliable natural key for this table.",
            "Per README: the manifest intentionally does not record its own file "
            "hash (self-reference avoidance); this is expected, not a gap.",
        ],
    }
    return report, kept_table, conflicts


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main() -> None:
    NORMALIZED_DIR.mkdir(parents=True, exist_ok=True)
    METADATA_DIR.mkdir(parents=True, exist_ok=True)

    quality_report: dict[str, Any] = {
        "generated_at": datetime.now().isoformat(),
        "source_dir": str(RAW_DIR),
        "tables": {},
    }
    all_conflicts: dict[str, Any] = {
        "generated_at": datetime.now().isoformat(),
        "tables": {},
    }

    validators = {
        "securities": validate_securities,
        "trading_calendar": validate_trading_calendar,
        "data_manifest": validate_data_manifest,
    }

    for name in TABLES:
        raw_path = RAW_DIR / f"{name}.parquet"
        table = pq.read_table(raw_path)

        report, kept_table, conflicts = validators[name](table)
        quality_report["tables"][name] = report
        all_conflicts["tables"][name] = conflicts

        # Schema fidelity check: Table.take() must preserve the exact schema.
        assert kept_table.schema.equals(table.schema), (
            f"{name}: schema mismatch after dedup -- refusing to write"
        )

        out_path = NORMALIZED_DIR / f"{name}.parquet"
        pq.write_table(kept_table, out_path)

        print(f"[{name}] raw={table.num_rows} normalized={kept_table.num_rows} "
              f"dropped={report['dedup']['rows_dropped']} -> {out_path}")

    QUALITY_REPORT_PATH.write_text(
        json.dumps(quality_report, indent=2, ensure_ascii=False, default=_json_default)
    )
    CONFLICTS_PATH.write_text(
        json.dumps(all_conflicts, indent=2, ensure_ascii=False, default=_json_default)
    )

    print(f"\nQuality report -> {QUALITY_REPORT_PATH}")
    print(f"Conflicts log  -> {CONFLICTS_PATH}")


if __name__ == "__main__":
    main()
