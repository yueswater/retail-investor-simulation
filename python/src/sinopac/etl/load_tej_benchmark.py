"""
load_tej_benchmark.py
=====================

Turn four TEJ Next exports into the small reference tables the 0050
comparison and the securities-lending estimate need. The raw exports stay
out of the repository; this script records how the committed tables in
`data/metadata/tej/` were made.

Inputs (TEJ Next, Taiwan database):

    --prices-xlsx      未調整股價(日), 0050, all columns        (data explorer)
    --dividends-xlsx   現金股息, 0050, all columns              (data explorer)
    --sbl-balance-csv  借券餘額, all companies, all columns     (data export)
    --sbl-trades-csv   借券成交資訊, all companies, all columns (data export)

Outputs in --out-dir:

    etf_0050_daily.parquet           same price columns as
                                     data/metadata/market/daily_prices.parquet
    etf_0050_cash_dividends.parquet  one row per cash distribution
    sbl_balance.parquet              daily lending balance, kept tickers only
    sbl_trades.parquet               lending deals with fee rate, kept tickers only
    SHA256SUMS

Kept tickers are 0050 plus every ticker with a fill in
`data/run_records/*_orders.parquet`, unless --tickers lists them.

`vwap` for 0050 is turnover / volume, the same definition as the delivered
price file. TEJ reports both in thousands, so it can differ from an
exchange-file VWAP in the third or fourth decimal; it is kept inside the
day's low-high range.

Reading .xlsx needs `openpyxl`, which is not a project dependency:
`pip install openpyxl` for this one script.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import hashlib
from decimal import ROUND_HALF_UP, Decimal
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

PRICE = pa.decimal128(18, 4)
MARKET_NAMES = {"TSE": "TWSE", "OTC": "TPEX"}
FOUR_PLACES = Decimal("0.0001")


def _date(value) -> dt.date | None:
    if value is None:
        return None
    text = str(value).strip().replace("/", "").replace("-", "")
    if not text:
        return None
    return dt.datetime.strptime(text[:8], "%Y%m%d").date()


def _decimal(value) -> Decimal | None:
    if value is None:
        return None
    text = str(value).strip().replace(",", "")
    if text in ("", "-"):
        return None
    return Decimal(text).quantize(FOUR_PLACES, rounding=ROUND_HALF_UP)


def _number(value) -> float | None:
    d = _decimal(value)
    return None if d is None else float(d)


def _integer(value) -> int | None:
    d = _decimal(value)
    return None if d is None else int(d)


def _read_xlsx(path: Path) -> list:
    import openpyxl

    sheet = openpyxl.load_workbook(path, read_only=True).worksheets[0]
    rows = sheet.iter_rows(values_only=True)
    header = [str(h).strip() for h in next(rows)]
    return [dict(zip(header, row)) for row in rows if row and row[0] is not None]


def _read_csv(path: Path, code_column: str, keep: set) -> list:
    with open(path, encoding="utf-8-sig", newline="") as fh:
        return [row for row in csv.DictReader(fh) if (row.get(code_column) or "").strip() in keep]


def traded_tickers(run_records: Path) -> set:
    tickers = set()
    for path in sorted(run_records.glob("*_orders.parquet")):
        table = pq.read_table(path, columns=["ticker", "status"])
        tickers.update(r["ticker"] for r in table.to_pylist() if r["status"] == "FILLED")
    return tickers


def build_prices(rows: list) -> pa.Table:
    out = []
    for r in rows:
        volume_k, turnover_k = _decimal(r["成交量(千股)"]), _decimal(r["成交值(千元)"])
        low, high = _decimal(r["最低價(元)"]), _decimal(r["最高價(元)"])
        vwap = None
        if volume_k:
            # Totals come in thousands, so the ratio can land a hair outside the
            # day's range (a one-price day, for instance): keep it inside.
            vwap = (turnover_k / volume_k).quantize(FOUR_PLACES, rounding=ROUND_HALF_UP)
            vwap = min(max(vwap, low), high)
        out.append(
            {
                "date": _date(r["年月日"]),
                "market": MARKET_NAMES.get(str(r["市場別"]).strip(), str(r["市場別"]).strip()),
                "ticker": str(r["證券代碼"]).strip(),
                "open": _decimal(r["開盤價(元)"]),
                "high": high,
                "low": low,
                "close": _decimal(r["收盤價(元)"]),
                "volume_shares": int(volume_k * 1000) if volume_k is not None else None,
                "turnover_twd": int(turnover_k * 1000) if turnover_k is not None else None,
                "vwap": vwap,
            }
        )
    out.sort(key=lambda r: r["date"])
    schema = pa.schema(
        [("date", pa.date32()), ("market", pa.string()), ("ticker", pa.string()),
         ("open", PRICE), ("high", PRICE), ("low", PRICE), ("close", PRICE),
         ("volume_shares", pa.int64()), ("turnover_twd", pa.int64()), ("vwap", PRICE)]
    )
    return pa.Table.from_pylist(out, schema=schema)


def build_dividends(rows: list) -> pa.Table:
    out = [
        {
            "ticker": str(r["公司"]).strip(),
            "ex_date": _date(r["除息日"]),
            "payment_date": _date(r["股息發放日"]),
            "cash_per_share": _decimal(r["息值(元)"]),
            "distribution_type": str(r["股息分配型態"]).strip(),
            "period_start": _date(r["盈餘分派_起日"]),
            "period_end": _date(r["盈餘分派_迄日"]),
            "announce_date": _date(r["除息公告日"]),
            "last_transfer_date": _date(r["最後過戶日"]),
            "prev_close": _decimal(r["前一日收盤價"]),
            "ex_reference_price": _decimal(r["除息(權)參考價(元)"]),
        }
        for r in rows
    ]
    out.sort(key=lambda r: r["ex_date"])
    schema = pa.schema(
        [("ticker", pa.string()), ("ex_date", pa.date32()), ("payment_date", pa.date32()),
         ("cash_per_share", PRICE), ("distribution_type", pa.string()),
         ("period_start", pa.date32()), ("period_end", pa.date32()),
         ("announce_date", pa.date32()), ("last_transfer_date", pa.date32()),
         ("prev_close", PRICE), ("ex_reference_price", PRICE)]
    )
    return pa.Table.from_pylist(out, schema=schema)


_BALANCE_COLUMNS = [
    ("total_borrowed_kshares", "合計-借券(千股)"),
    ("total_returned_kshares", "合計-還券(千股)"),
    ("total_balance_kshares", "合計-借券餘額(千股)"),
    ("total_balance_value_twd", "合計-借券餘額市值(元)"),
    ("exchange_borrowed_kshares", "証交所-借券(千股)"),
    ("exchange_returned_kshares", "証交所-還券(千股)"),
    ("exchange_balance_kshares", "証交所-借券餘額(千股)"),
    ("exchange_balance_value_twd", "証交所-借券餘額市值(元)"),
    ("broker_borrowed_kshares", "證商/證金-借券(千股)"),
    ("broker_returned_kshares", "證商/證金-還券(千股)"),
    ("broker_balance_kshares", "證商/證金-借券餘額(千股)"),
    ("broker_balance_value_twd", "證商/證金借券餘額市值(元)"),
]


def build_sbl_balance(rows: list) -> pa.Table:
    out = []
    for r in rows:
        row = {
            "date": _date(r["年月日"]),
            "ticker": r["公司代碼"].strip(),
            "market": MARKET_NAMES.get(r["市場別"].strip(), r["市場別"].strip()),
            "close": _decimal(r["收盤價(元)"]),
        }
        for name, source in _BALANCE_COLUMNS:
            row[name] = _integer(r[source])
        out.append(row)
    out.sort(key=lambda r: (r["date"], r["ticker"]))
    schema = pa.schema(
        [("date", pa.date32()), ("ticker", pa.string()), ("market", pa.string()), ("close", PRICE)]
        + [(name, pa.int64()) for name, _ in _BALANCE_COLUMNS]
    )
    return pa.Table.from_pylist(out, schema=schema)


def build_sbl_trades(rows: list) -> pa.Table:
    out = [
        {
            "date": _date(r["年月"]),
            "ticker": r["公司碼"].strip(),
            "sequence": _integer(r["序號"]),
            "method": r["交易方式"].strip(),
            "lots": _integer(r["成交張數"]),
            "fee_rate_pct": _number(r["成交費率%"]),
            "close": _decimal(r["收盤價"]),
            "return_date": _date(None if r["還券日期"].strip() in ("", "-") else r["還券日期"]),
            "loan_days": _integer(r["借券天數"]),
        }
        for r in rows
    ]
    out.sort(key=lambda r: (r["date"], r["ticker"], r["sequence"] or 0))
    schema = pa.schema(
        [("date", pa.date32()), ("ticker", pa.string()), ("sequence", pa.int32()),
         ("method", pa.string()), ("lots", pa.int64()), ("fee_rate_pct", pa.float64()),
         ("close", PRICE), ("return_date", pa.date32()), ("loan_days", pa.int32())]
    )
    return pa.Table.from_pylist(out, schema=schema)


def write_checksums(out_dir: Path) -> None:
    lines = [
        f"{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}"
        for path in sorted(out_dir.glob("*.parquet"))
    ]
    (out_dir / "SHA256SUMS").write_text("\n".join(lines) + "\n")


def main(argv: list | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--prices-xlsx", required=True, type=Path)
    parser.add_argument("--dividends-xlsx", required=True, type=Path)
    parser.add_argument("--sbl-balance-csv", required=True, type=Path)
    parser.add_argument("--sbl-trades-csv", required=True, type=Path)
    parser.add_argument("--run-records", default=Path("data/run_records"), type=Path)
    parser.add_argument("--tickers", nargs="*", help="tickers to keep in the lending tables")
    parser.add_argument("--out-dir", default=Path("data/metadata/tej"), type=Path)
    args = parser.parse_args(argv)

    keep = set(args.tickers) if args.tickers else traded_tickers(args.run_records) | {"0050"}
    args.out_dir.mkdir(parents=True, exist_ok=True)

    tables = {
        "etf_0050_daily.parquet": build_prices(_read_xlsx(args.prices_xlsx)),
        "etf_0050_cash_dividends.parquet": build_dividends(_read_xlsx(args.dividends_xlsx)),
        "sbl_balance.parquet": build_sbl_balance(_read_csv(args.sbl_balance_csv, "公司代碼", keep)),
        "sbl_trades.parquet": build_sbl_trades(_read_csv(args.sbl_trades_csv, "公司碼", keep)),
    }
    for name, table in tables.items():
        pq.write_table(table, args.out_dir / name, compression="zstd")
        print(f"{name}: {table.num_rows:,} rows")
    write_checksums(args.out_dir)
    print(f"kept {len(keep)} tickers in the lending tables; wrote {args.out_dir}/SHA256SUMS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
