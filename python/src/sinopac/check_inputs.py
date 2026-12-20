"""Validate local input formats without emitting records or market values."""
import argparse
import json
from pathlib import Path

import pandas as pd
import pyarrow.parquet as pq

from sinopac.paths import DATA

SCHEMA = json.loads(Path(__file__).with_name("input_schema.json").read_text())


def check(path, spec):
    columns = spec["columns"]
    key = spec["key"]
    parquet = path.suffix == ".parquet"
    if parquet:
        fields = {f.name: str(f.type) for f in pq.read_schema(path)}
    else:
        fields = pd.read_csv(path, nrows=0).columns
    missing = set(columns).difference(fields)
    if missing:
        raise ValueError("缺少欄位 " + ", ".join(sorted(missing)))
    if parquet:
        errors = [f"{k} 應為 {v}" for k, v in columns.items() if fields[k] != v]
        if errors:
            raise ValueError(", ".join(errors))
        df = pd.read_parquet(path, columns=key)
    else:
        df = pd.read_csv(path, dtype=str, keep_default_na=False)
        for k, kind in columns.items():
            values = df.loc[df[k].ne(""), k]
            if kind == "YYYYMMDD or 0":
                values = values[values.ne("0")]
                kind = "YYYYMMDD"
            if kind == "YYYY-MM-DD":
                if not values.str.fullmatch(r"\d{4}-\d{2}-\d{2}").all() or pd.to_datetime(
                    values, format="%Y-%m-%d", errors="coerce"
                ).isna().any():
                    raise ValueError(f"{k} 日期格式須為 {kind}")
            if kind in ("YYYYMMDD", "YYYYMM"):
                fmt = "%Y%m%d" if kind == "YYYYMMDD" else "%Y%m"
                if not values.str.fullmatch(r"\d{%d}" % len(kind)).all() or pd.to_datetime(
                    values, format=fmt, errors="coerce"
                ).isna().any():
                    raise ValueError(f"{k} 日期格式須為 {kind}")
            if kind == "integer" and not values.str.fullmatch(r"-?\d+").all():
                raise ValueError(f"{k} 須為整數")
            if kind == "number" and pd.to_numeric(values, errors="coerce").isna().any():
                raise ValueError(f"{k} 須為數字")
    if df.empty:
        raise ValueError("資料表為空")
    if df[key].isna().any().any() or df[key].eq("").any().any():
        raise ValueError("主鍵缺值")
    if df.duplicated(key).any():
        raise ValueError("主鍵重複 " + ", ".join(key))
    if path.name == "monthly_full.csv" and (df.formation_month >= df.decision_month).any():
        raise ValueError("形成月須早於決策月")
    if path.name == "etf_0050_daily.parquet":
        if not df.date.is_monotonic_increasing:
            raise ValueError("日期須由早至晚排列")
        dates = pd.to_datetime(df.date)
        period = dates[dates >= "2025-11-26"]
        if len(period) != 242 or str(period.min().date()) != "2025-11-26" or str(period.max().date()) != "2026-11-26":
            raise ValueError("研究期間須涵蓋 242 個交易日")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, default=DATA)
    parser.add_argument("--group", choices=sorted({s["group"] for s in SCHEMA.values()}))
    args = parser.parse_args()
    failed = 0
    for pattern, spec in SCHEMA.items():
        if args.group and spec["group"] != args.group:
            continue
        for run in (["cli_sol_high", "cli_terra_high"] if "{run}" in pattern else [""]):
            name = pattern.format(run=run)
            try:
                check(args.data / name, spec)
            except FileNotFoundError:
                print(name, "找不到檔案")
            except (ValueError, OSError) as exc:
                print(name, str(exc) if type(exc) is ValueError else "讀取失敗")
            else:
                print(name, "OK")
                continue
            failed += 1
    return int(failed > 0)


if __name__ == "__main__":
    raise SystemExit(main())
