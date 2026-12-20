#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
validate_prices.py — Phase 1 ETL validation / normalization for the two large
price tables in the "已整理但保留已知缺口" market-data delivery.

Scope (per data/raw/market-data/README.txt and task instructions):
    - daily_prices.parquet   (473,712 rows, per-stock daily OHLCV)
    - market_indices.parquet (74,740 rows, TW/US index daily OHLC)

Hard rules this script obeys:
    1. Never fabricate a missing value. NULL in, NULL out.
    2. Never backfill NULL with 0 / False, never carry forward a prior day's
       price to simulate a trade that may not have happened.
    3. Never touch numeric precision. Output parquet files are written with
       the *exact* pyarrow schema of the raw files (decimal128(18,4) stays
       decimal128(18,4), int64 stays int64, etc.) — no cast through
       pandas/float, which would lose precision on amount columns.
    4. The only permitted row-level transformation is removing rows that are
       complete, column-for-column duplicates of another row sharing the
       same primary key. If a primary key is duplicated but some other
       column differs, that is a genuine conflict, not a duplicate — this
       script does NOT silently pick a winner. All such rows are kept as-is
       in the normalized output and the conflict is written to the conflict
       log for a human to adjudicate.

This script is read-only with respect to data/raw/ — it only reads from
there. It is safe to re-run; outputs are overwritten deterministically from
the raw inputs each time.

Usage:
    python -m sinopac.etl.validate_prices
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import datetime as dt
import decimal
import json
from pathlib import Path
from typing import Any

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

# --------------------------------------------------------------------------
# Paths
# --------------------------------------------------------------------------
ROOT = REPO_ROOT
RAW_DIR = ROOT / "data" / "raw" / "market-data"
NORM_DIR = ROOT / "data" / "normalized"
META_DIR = ROOT / "data" / "metadata"

DAILY_PRICES_RAW = RAW_DIR / "daily_prices.parquet"
MARKET_INDICES_RAW = RAW_DIR / "market_indices.parquet"

DAILY_PRICES_OUT = NORM_DIR / "daily_prices.parquet"
MARKET_INDICES_OUT = NORM_DIR / "market_indices.parquet"

QUALITY_REPORT_OUT = META_DIR / "quality_report_prices.json"
CONFLICTS_OUT = META_DIR / "conflicts_prices.json"

# --------------------------------------------------------------------------
# Table definitions
# --------------------------------------------------------------------------
DAILY_PRICES_COLUMNS = [
    "date", "market", "ticker", "open", "high", "low", "close",
    "volume_shares", "turnover_twd", "vwap",
    "source_file", "source_table", "source_row",
]
DAILY_PRICES_PK = ["date", "market", "ticker"]
DAILY_PRICES_ROW_ID = ["source_file", "source_table", "source_row"]

MARKET_INDICES_COLUMNS = [
    "index_code", "market", "date", "open", "high", "low", "close",
    "published_at", "source_file", "source_row",
    "price_validation_status", "publication_time_status", "point_in_time_ready",
]
MARKET_INDICES_PK = ["date", "index_code"]
MARKET_INDICES_ROW_ID = ["source_file", "source_row"]

# Fields section 3.3 of the original spec document reportedly lists for
# market_indices (as relayed in the task brief — this script does not have
# direct access to that spec document, so this list should be reconciled
# against the real document by whoever owns it; it is recorded here only to
# make the observed gap explicit and auditable).
MARKET_INDICES_SPEC_3_3_FIELDS_REPORTED = [
    "index_code", "market", "date", "open", "high", "low", "close",
    "published_at", "return_pct", "source_id",
]


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------
def jsonify(value: Any) -> Any:
    """Make a scalar JSON-serializable without changing its represented value."""
    if value is None:
        return None
    if isinstance(value, decimal.Decimal):
        return str(value)
    if isinstance(value, (dt.date, dt.datetime)):
        return value.isoformat()
    try:
        import numpy as np
        if isinstance(value, np.generic):
            return value.item()
    except ImportError:
        pass
    return value


def row_dict_jsonify(d: dict) -> dict:
    return {k: jsonify(v) for k, v in d.items()}


def df_to_jsonable_records(df) -> list[dict]:
    return [row_dict_jsonify(r) for r in df.to_dict(orient="records")]


def null_counts(con, parquet_path: Path, columns: list[str]) -> dict:
    exprs = ", ".join(
        f'SUM(CASE WHEN "{c}" IS NULL THEN 1 ELSE 0 END) AS "{c}"' for c in columns
    )
    df = con.execute(
        f"SELECT {exprs} FROM read_parquet('{parquet_path.as_posix()}')"
    ).fetchdf()
    return {c: int(df.iloc[0][c]) for c in columns}


def analyze_duplicates(
    con, parquet_path: Path, pk_cols: list[str], row_id_cols: list[str],
    all_cols: list[str], table_label: str,
) -> tuple[dict, list[dict], set[tuple]]:
    """
    Detect primary-key duplicates and classify every row that shares a
    duplicated primary key into one of two buckets, computed in a single
    SQL pass (no fabrication, no per-row python loop over the whole table):

      - exact duplicate: every column (including provenance columns) is
        identical across ALL rows sharing this primary key -> the group
        collapses to a single row; the extra copies are the ones dropped.
      - conflicting duplicate: same primary key, but at least one row in
        the group differs from the rest in some column -> NOT resolved.
        Every row in that group is kept untouched in the normalized
        output, and the whole group is logged to the conflict file.

    Returns (stats, conflict_records, row_ids_to_drop).
    """
    pk_list = ", ".join(f'"{c}"' for c in pk_cols)
    all_list = ", ".join(f'"{c}"' for c in all_cols)
    row_id_list = ", ".join(f'"{c}"' for c in row_id_cols)

    sql = f"""
        WITH ranked AS (
            SELECT
                {all_list},
                COUNT(*) OVER (PARTITION BY {pk_list}) AS pk_count,
                COUNT(*) OVER (PARTITION BY {all_list}) AS full_count,
                ROW_NUMBER() OVER (
                    PARTITION BY {all_list} ORDER BY {row_id_list}
                ) AS full_rn
            FROM read_parquet('{parquet_path.as_posix()}')
        )
        SELECT * FROM ranked WHERE pk_count > 1
        ORDER BY {pk_list}
    """
    dup_rows_df = con.execute(sql).fetchdf()

    stats = {
        "pk_duplicate_rows_total": int(len(dup_rows_df)),
        "exact_duplicate_groups": 0,
        "exact_duplicate_rows_dropped": 0,
        "conflicting_pk_groups_kept_unresolved": 0,
        "conflicting_pk_rows_kept_unresolved": 0,
    }
    conflicts: list[dict] = []
    row_ids_to_drop: set[tuple] = set()

    if len(dup_rows_df) == 0:
        stats["pk_duplicate_groups"] = 0
        return stats, conflicts, row_ids_to_drop

    group_cols = pk_cols
    n_groups = 0
    for pk_values, group in dup_rows_df.groupby(group_cols, dropna=False):
        n_groups += 1
        pk_values_tuple = pk_values if isinstance(pk_values, tuple) else (pk_values,)
        pk_dict = {c: v for c, v in zip(group_cols, pk_values_tuple)}
        is_exact = bool((group["full_count"] == group["pk_count"]).all())
        row_records = df_to_jsonable_records(
            group.drop(columns=["pk_count", "full_count", "full_rn"])
        )

        if is_exact:
            stats["exact_duplicate_groups"] += 1
            stats["exact_duplicate_rows_dropped"] += int(len(group) - 1)
            # keep full_rn == 1, drop the rest
            drop_df = group[group["full_rn"] != 1]
            for _, r in drop_df.iterrows():
                row_ids_to_drop.add(tuple(r[c] for c in row_id_cols))
            conflicts.append({
                "table": table_label,
                "conflict_type": "exact_duplicate_collapsed",
                "primary_key": row_dict_jsonify(pk_dict),
                "row_count": int(len(group)),
                "rows": row_records,
                "resolution": "kept_1_row_dropped_remaining_byte_identical_copies",
            })
        else:
            stats["conflicting_pk_groups_kept_unresolved"] += 1
            stats["conflicting_pk_rows_kept_unresolved"] += int(len(group))
            conflicts.append({
                "table": table_label,
                "conflict_type": "pk_duplicate_differing_values",
                "primary_key": row_dict_jsonify(pk_dict),
                "row_count": int(len(group)),
                "rows": row_records,
                "resolution": "NOT_RESOLVED_all_rows_kept_requires_manual_review",
            })

    stats["pk_duplicate_groups"] = n_groups
    return stats, conflicts, row_ids_to_drop


def write_deduped_parquet(
    raw_path: Path, out_path: Path, row_id_cols: list[str],
    row_ids_to_drop: set[tuple],
) -> dict:
    """
    Reads the raw parquet with pyarrow (preserving its exact schema),
    drops only the rows whose row-id tuple is in `row_ids_to_drop`
    (byte-identical duplicate extras — see analyze_duplicates), and writes
    the result back out with the identical pyarrow schema. No column is
    cast, widened, or narrowed.
    """
    table = pq.read_table(raw_path)
    original_schema = table.schema
    n_before = table.num_rows

    if row_ids_to_drop:
        cols_py = [table.column(c).to_pylist() for c in row_id_cols]
        n = table.num_rows
        keep_mask = [
            tuple(cols_py[j][i] for j in range(len(row_id_cols))) not in row_ids_to_drop
            for i in range(n)
        ]
        table = table.filter(pa.array(keep_mask, type=pa.bool_()))

    out_path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(table, out_path)

    # Self-check: schema must be byte-identical to the raw schema, and the
    # row count must only have shrunk by exactly the number of rows we
    # intended to drop.
    written_schema = pq.read_schema(out_path)
    assert written_schema.equals(original_schema), (
        f"Schema drift writing {out_path}: {written_schema} != {original_schema}"
    )
    n_after = table.num_rows
    assert n_before - n_after == len(row_ids_to_drop), (
        "Row count after de-dup does not match the number of rows marked for drop"
    )

    return {
        "schema_preserved": True,
        "rows_before": int(n_before),
        "rows_dropped": int(len(row_ids_to_drop)),
        "rows_after": int(n_after),
    }


# --------------------------------------------------------------------------
# daily_prices validation
# --------------------------------------------------------------------------
def validate_daily_prices(con) -> tuple[dict, list[dict]]:
    p = DAILY_PRICES_RAW.as_posix()
    report: dict = {"table": "daily_prices", "source_path": str(DAILY_PRICES_RAW)}

    report["row_count_raw"] = con.execute(
        f"SELECT COUNT(*) FROM read_parquet('{p}')"
    ).fetchone()[0]

    report["null_counts"] = null_counts(con, DAILY_PRICES_RAW, DAILY_PRICES_COLUMNS)

    dup_stats, conflicts, row_ids_to_drop = analyze_duplicates(
        con, DAILY_PRICES_RAW, DAILY_PRICES_PK, DAILY_PRICES_ROW_ID,
        DAILY_PRICES_COLUMNS, "daily_prices",
    )
    report["duplicate_primary_key"] = dup_stats

    # OHLC logic: low <= open/close/high <= high, checked only where the
    # specific pair of fields being compared is non-null.
    ohlc_df = con.execute(f"""
        SELECT
            SUM(CASE WHEN low IS NOT NULL AND open  IS NOT NULL AND low > open  THEN 1 ELSE 0 END) AS low_gt_open,
            SUM(CASE WHEN low IS NOT NULL AND close IS NOT NULL AND low > close THEN 1 ELSE 0 END) AS low_gt_close,
            SUM(CASE WHEN low IS NOT NULL AND high  IS NOT NULL AND low > high  THEN 1 ELSE 0 END) AS low_gt_high,
            SUM(CASE WHEN high IS NOT NULL AND open  IS NOT NULL AND high < open  THEN 1 ELSE 0 END) AS high_lt_open,
            SUM(CASE WHEN high IS NOT NULL AND close IS NOT NULL AND high < close THEN 1 ELSE 0 END) AS high_lt_close,
            SUM(CASE WHEN open IS NOT NULL AND high IS NOT NULL AND low IS NOT NULL AND close IS NOT NULL
                     AND NOT (low <= open AND low <= close AND low <= high AND open <= high AND close <= high)
                     THEN 1 ELSE 0 END) AS any_violation_rows_all_fields_present
        FROM read_parquet('{p}')
    """).fetchdf()
    report["ohlc_violations"] = {k: int(v) for k, v in ohlc_df.iloc[0].to_dict().items()}

    # vwap vs turnover_twd/volume_shares, only where both inputs and vwap
    # are non-null and volume_shares > 0 (otherwise vwap is defined as NULL
    # per README and there is nothing to compare).
    vwap_df = con.execute(f"""
        WITH c AS (
            SELECT
                CAST(vwap AS DOUBLE) AS vwap_d,
                CAST(turnover_twd AS DOUBLE) / CAST(volume_shares AS DOUBLE) AS computed_vwap
            FROM read_parquet('{p}')
            WHERE vwap IS NOT NULL AND turnover_twd IS NOT NULL
              AND volume_shares IS NOT NULL AND volume_shares > 0
        )
        SELECT
            COUNT(*) AS n_comparable,
            MIN(ABS(vwap_d - computed_vwap)) AS min_abs_diff,
            MAX(ABS(vwap_d - computed_vwap)) AS max_abs_diff,
            AVG(ABS(vwap_d - computed_vwap)) AS avg_abs_diff,
            MEDIAN(ABS(vwap_d - computed_vwap)) AS median_abs_diff,
            SUM(CASE WHEN ABS(vwap_d - computed_vwap) > 0.0001 THEN 1 ELSE 0 END) AS n_diff_gt_0_0001,
            SUM(CASE WHEN ABS(vwap_d - computed_vwap) > 0.01 THEN 1 ELSE 0 END) AS n_diff_gt_0_01
        FROM c
    """).fetchdf().iloc[0].to_dict()
    report["vwap_vs_computed_distribution"] = {k: jsonify(v) for k, v in vwap_df.items()}

    # vwap populated despite no valid volume/turnover basis (should be 0 by rule).
    report["vwap_populated_without_valid_volume_turnover"] = con.execute(f"""
        SELECT COUNT(*) FROM read_parquet('{p}')
        WHERE vwap IS NOT NULL AND (volume_shares IS NULL OR volume_shares = 0 OR turnover_twd IS NULL)
    """).fetchone()[0]

    # volume_shares NULL or 0 but a price field is non-null -- this should
    # NOT be treated as "had a trade"; count how many such rows exist.
    report["zero_or_null_volume_but_priced_rows"] = con.execute(f"""
        SELECT COUNT(*) FROM read_parquet('{p}')
        WHERE (volume_shares IS NULL OR volume_shares = 0)
          AND (open IS NOT NULL OR high IS NOT NULL OR low IS NOT NULL OR close IS NOT NULL)
    """).fetchone()[0]

    # Converse data-quality signal (not explicitly requested, kept for
    # completeness per README's "缺值不代表停牌"): non-zero volume recorded
    # but price fields missing.
    report["nonzero_volume_but_price_fields_null_rows"] = con.execute(f"""
        SELECT COUNT(*) FROM read_parquet('{p}')
        WHERE volume_shares IS NOT NULL AND volume_shares <> 0 AND open IS NULL
    """).fetchone()[0]
    report["nonzero_volume_but_price_fields_null_breakdown_by_market"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT market, COUNT(*) AS row_count, COUNT(DISTINCT ticker) AS ticker_count,
                   MIN(date) AS date_min, MAX(date) AS date_max
            FROM read_parquet('{p}')
            WHERE volume_shares IS NOT NULL AND volume_shares <> 0 AND open IS NULL
            GROUP BY market ORDER BY market
        """).fetchdf()
    )

    report["market_coverage"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT market, COUNT(*) AS row_count, COUNT(DISTINCT ticker) AS ticker_count,
                   MIN(date) AS date_min, MAX(date) AS date_max
            FROM read_parquet('{p}')
            GROUP BY market ORDER BY market
        """).fetchdf()
    )

    return report, conflicts, row_ids_to_drop  # type: ignore[return-value]


# --------------------------------------------------------------------------
# market_indices validation
# --------------------------------------------------------------------------
def validate_market_indices(con) -> tuple[dict, list[dict], set[tuple]]:
    p = MARKET_INDICES_RAW.as_posix()
    report: dict = {"table": "market_indices", "source_path": str(MARKET_INDICES_RAW)}

    report["row_count_raw"] = con.execute(
        f"SELECT COUNT(*) FROM read_parquet('{p}')"
    ).fetchone()[0]

    report["null_counts"] = null_counts(con, MARKET_INDICES_RAW, MARKET_INDICES_COLUMNS)

    dup_stats, conflicts, row_ids_to_drop = analyze_duplicates(
        con, MARKET_INDICES_RAW, MARKET_INDICES_PK, MARKET_INDICES_ROW_ID,
        MARKET_INDICES_COLUMNS, "market_indices",
    )
    report["duplicate_primary_key"] = dup_stats

    ohlc_df = con.execute(f"""
        SELECT
            SUM(CASE WHEN low IS NOT NULL AND open  IS NOT NULL AND low > open  THEN 1 ELSE 0 END) AS low_gt_open,
            SUM(CASE WHEN low IS NOT NULL AND close IS NOT NULL AND low > close THEN 1 ELSE 0 END) AS low_gt_close,
            SUM(CASE WHEN low IS NOT NULL AND high  IS NOT NULL AND low > high  THEN 1 ELSE 0 END) AS low_gt_high,
            SUM(CASE WHEN high IS NOT NULL AND open  IS NOT NULL AND high < open  THEN 1 ELSE 0 END) AS high_lt_open,
            SUM(CASE WHEN high IS NOT NULL AND close IS NOT NULL AND high < close THEN 1 ELSE 0 END) AS high_lt_close,
            SUM(CASE WHEN open IS NOT NULL AND high IS NOT NULL AND low IS NOT NULL AND close IS NOT NULL
                     AND NOT (low <= open AND low <= close AND low <= high AND open <= high AND close <= high)
                     THEN 1 ELSE 0 END) AS any_violation_rows_all_fields_present
        FROM read_parquet('{p}')
    """).fetchdf()
    report["ohlc_violations"] = {k: int(v) for k, v in ohlc_df.iloc[0].to_dict().items()}

    # README claims published_at is currently entirely NULL. Verify directly.
    non_null_published_at = con.execute(f"""
        SELECT COUNT(*) FROM read_parquet('{p}') WHERE published_at IS NOT NULL
    """).fetchone()[0]
    report["published_at_all_null"] = {
        "claimed_in_readme": True,
        "verified": non_null_published_at == 0,
        "non_null_count": int(non_null_published_at),
    }

    report["point_in_time_ready_distribution"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT point_in_time_ready, COUNT(*) AS row_count
            FROM read_parquet('{p}') GROUP BY point_in_time_ready ORDER BY point_in_time_ready
        """).fetchdf()
    )
    report["price_validation_status_distribution"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT price_validation_status, COUNT(*) AS row_count
            FROM read_parquet('{p}') GROUP BY price_validation_status ORDER BY row_count DESC
        """).fetchdf()
    )
    report["publication_time_status_distribution"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT publication_time_status, COUNT(*) AS row_count
            FROM read_parquet('{p}') GROUP BY publication_time_status ORDER BY row_count DESC
        """).fetchdf()
    )

    report["market_coverage"] = df_to_jsonable_records(
        con.execute(f"""
            SELECT market, COUNT(*) AS row_count, COUNT(DISTINCT index_code) AS index_code_count,
                   MIN(date) AS date_min, MAX(date) AS date_max
            FROM read_parquet('{p}') GROUP BY market ORDER BY market
        """).fetchdf()
    )

    index_coverage_df = con.execute(f"""
        SELECT
            index_code, market, COUNT(*) AS row_count,
            MIN(date) AS date_min, MAX(date) AS date_max,
            SUM(CASE WHEN open IS NULL THEN 1 ELSE 0 END) AS null_open,
            SUM(CASE WHEN high IS NULL THEN 1 ELSE 0 END) AS null_high,
            SUM(CASE WHEN low IS NULL THEN 1 ELSE 0 END) AS null_low,
            SUM(CASE WHEN close IS NULL THEN 1 ELSE 0 END) AS null_close
        FROM read_parquet('{p}')
        GROUP BY index_code, market
        ORDER BY index_code
    """).fetchdf()
    report["index_code_coverage_summary"] = {
        "distinct_index_codes": int(len(index_coverage_df)),
        "rows_per_index_min": int(index_coverage_df["row_count"].min()),
        "rows_per_index_max": int(index_coverage_df["row_count"].max()),
        "rows_per_index_avg": float(index_coverage_df["row_count"].mean()),
    }
    report["index_code_coverage"] = df_to_jsonable_records(index_coverage_df)

    # Actual schema vs. what section 3.3 of the spec reportedly lists.
    actual_fields = MARKET_INDICES_COLUMNS
    spec_fields = MARKET_INDICES_SPEC_3_3_FIELDS_REPORTED
    report["schema_vs_spec_3_3"] = {
        "actual_fields": actual_fields,
        "spec_3_3_fields_as_reported_in_task_brief": spec_fields,
        "note": (
            "此腳本未取得規格書 3.3 節原始文件，以上 spec 欄位清單係依任務說明轉述，"
            "僅供記錄差異存在，實際欄位異動仍需由規格書擁有者核對確認。"
        ),
        "fields_in_spec_but_missing_from_actual": [
            c for c in spec_fields if c not in actual_fields
        ],
        "fields_in_actual_but_not_in_spec": [
            c for c in actual_fields if c not in spec_fields
        ],
    }

    return report, conflicts, row_ids_to_drop


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------
def main() -> None:
    META_DIR.mkdir(parents=True, exist_ok=True)
    NORM_DIR.mkdir(parents=True, exist_ok=True)

    con = duckdb.connect()

    dp_report, dp_conflicts, dp_drop_ids = validate_daily_prices(con)
    mi_report, mi_conflicts, mi_drop_ids = validate_market_indices(con)

    dp_write_stats = write_deduped_parquet(
        DAILY_PRICES_RAW, DAILY_PRICES_OUT, DAILY_PRICES_ROW_ID, dp_drop_ids,
    )
    mi_write_stats = write_deduped_parquet(
        MARKET_INDICES_RAW, MARKET_INDICES_OUT, MARKET_INDICES_ROW_ID, mi_drop_ids,
    )

    dp_report["normalized_output"] = {
        "path": str(DAILY_PRICES_OUT),
        **dp_write_stats,
    }
    mi_report["normalized_output"] = {
        "path": str(MARKET_INDICES_OUT),
        **mi_write_stats,
    }

    quality_report = {
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "script": "python/src/sinopac/etl/validate_prices.py",
        "inputs": {
            "daily_prices": str(DAILY_PRICES_RAW),
            "market_indices": str(MARKET_INDICES_RAW),
        },
        "daily_prices": dp_report,
        "market_indices": mi_report,
    }

    all_conflicts = dp_conflicts + mi_conflicts
    conflicts_report = {
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "script": "python/src/sinopac/etl/validate_prices.py",
        "total_conflict_groups": len(all_conflicts),
        "conflicts": all_conflicts,
    }

    QUALITY_REPORT_OUT.write_text(
        json.dumps(quality_report, ensure_ascii=False, indent=2, default=jsonify),
        encoding="utf-8",
    )
    CONFLICTS_OUT.write_text(
        json.dumps(conflicts_report, ensure_ascii=False, indent=2, default=jsonify),
        encoding="utf-8",
    )

    print(f"[validate_prices] daily_prices raw={dp_report['row_count_raw']} "
          f"normalized={dp_write_stats['rows_after']} "
          f"dropped={dp_write_stats['rows_dropped']}")
    print(f"[validate_prices] market_indices raw={mi_report['row_count_raw']} "
          f"normalized={mi_write_stats['rows_after']} "
          f"dropped={mi_write_stats['rows_dropped']}")
    print(f"[validate_prices] total unresolved/exact duplicate groups logged: "
          f"{len(all_conflicts)}")
    print(f"[validate_prices] wrote {QUALITY_REPORT_OUT}")
    print(f"[validate_prices] wrote {CONFLICTS_OUT}")


if __name__ == "__main__":
    main()
