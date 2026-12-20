"""銀行每戶收入情境：散戶人設組原交易的手續費，對比 0050 定期定額／一次買進的手續費加借券分潤。

只讀倉庫內既有資料，不呼叫模型 API。產出 results/report/bank_revenue.csv，每列一條路徑：
  path                     Sol_retail、Terra_retail、dca_0050、hold_0050
  commission_twd           全期每戶手續費（元）。散戶人設組取自 product_check.csv；0050 路徑為買進金額內含的手續費
  avg_holding_twd          每日持股市值的全期平均（元，含尚未買進的日子）。散戶人設組取每日帳的 holdings_value_twd
  dividend_twd             全期每戶入帳現金股利（元）
  sbl_bank_util10_twd      借券分潤：平均持股市值 × 0050 借券費率 × 出借 10% × 銀行分得一半（僅 0050 路徑）
  sbl_bank_util100_twd     同上，持股全數出借
  bank_total_util100_twd   手續費 + 全數出借的借券分潤
  client_sbl_util100_twd   客戶分得的借券收入（全數出借、客戶分得另一半）
  div_enhance_util100_pct  股息增益：客戶借券收入 ÷ 現金股利（%）
  breakeven_x_sol/_terra   持股部位須為期初本金的幾倍，全數出借的借券分潤加手續費才等於該模型散戶人設組的手續費
假設：0050 路徑以散戶人設組的平均期初本金計算；借券費率取同期 0050 借券成交量加權費率並視為年率（TEJ 未另外查證）；
散戶人設組持有個股，倉庫內個股借券費率不全，不計借券收入。
"""
from sinopac.paths import REPORT_RESULTS
import sys
from pathlib import Path

import pandas as pd

sys.dont_write_bytecode = True
from sinopac.report import product_check as pc  # noqa: E402

OUT = REPORT_RESULTS
SPLIT = 0.50


def etf_path(buys: dict, d: pd.DataFrame, div: pd.DataFrame) -> dict:
    cash, sh, comm, dv, hold, vals, entitled = 1.0, 0.0, 0.0, 0.0, [], [], {}
    for dt, row in d.iterrows():
        for _, e in div.iterrows():
            if dt == e.ex_date:
                entitled[e.payment_date] = entitled.get(e.payment_date, 0.0) + sh * e.cash_per_share
        if dt in buys:
            sh += buys[dt] / (row.vwap * (1 + pc.FEE))
            comm += buys[dt] * pc.FEE / (1 + pc.FEE)
            cash -= buys[dt]
        paid = entitled.pop(dt, 0.0)
        cash += paid
        dv += paid
        hold.append(sh * row.close)
        vals.append(cash + sh * row.close + sum(entitled.values()))
    return {"commission": comm, "avg_holding": sum(hold) / len(hold), "dividend": dv, "ret": vals[-1] - 1}


def main() -> None:
    P = pd.read_csv(OUT / "product_check.csv").set_index(["model", "group"])
    K = float(P.loc[("Sol", "retail"), "initial_capital_twd"])
    rate = pc.sbl_rate()
    d = pd.read_parquet(pc.TEJ / "etf_0050_daily.parquet")
    d["date"] = pd.to_datetime(d["date"])
    for c in ["close", "vwap"]:
        d[c] = d[c].astype(float)
    d = d[d["date"] >= "2025-11-26"].set_index("date")
    div = pd.read_parquet(pc.TEJ / "etf_0050_cash_dividends.parquet")
    for c in ["ex_date", "payment_date"]:
        div[c] = pd.to_datetime(div[c])
    div["cash_per_share"] = div["cash_per_share"].astype(float)
    months = d.index.to_period("M")
    firsts = [d.index[months == p][0] for p in pd.period_range("2025-12", "2026-11", freq="M")]
    hold = etf_path({pd.Timestamp("2025-11-27"): 1.0}, d, div)
    dca = etf_path({f: 1 / 12 for f in firsts}, d, div)
    ref = pc.etf_paths()
    assert abs(hold["ret"] - ref["hold_return"]) < 1e-12 and abs(dca["ret"] - ref["dca_return"]) < 1e-12

    rows = []
    for m, tag in [("Sol", "cli_sol_high"), ("Terra", "cli_terra_high")]:
        a = pd.read_parquet(pc.RR / f"{tag}_daily_accounts.parquet")
        a = a[a["group"] == "retail"]
        per = a.groupby("agent_id").agg(h=("holdings_value_twd", "mean"), dv=("dividend_cash_twd", "sum"),
                                        c=("commission_twd", "sum"))
        comm = float(P.loc[(m, "retail"), "commission_twd"])
        assert abs(per["c"].mean() - comm) < 0.5, (per["c"].mean(), comm)
        rows.append({"path": f"{m}_retail", "commission_twd": comm, "avg_holding_twd": per["h"].mean(),
                     "dividend_twd": per["dv"].mean()})
    for name, r in [("dca_0050", dca), ("hold_0050", hold)]:
        row = {"path": name, "commission_twd": r["commission"] * K, "avg_holding_twd": r["avg_holding"] * K,
               "dividend_twd": r["dividend"] * K}
        row["sbl_bank_util10_twd"] = row["avg_holding_twd"] * rate * 0.10 * SPLIT
        row["sbl_bank_util100_twd"] = row["avg_holding_twd"] * rate * SPLIT
        row["client_sbl_util100_twd"] = row["avg_holding_twd"] * rate * (1 - SPLIT)
        row["div_enhance_util100_pct"] = 100 * row["client_sbl_util100_twd"] / row["dividend_twd"]
        for m in ["Sol", "Terra"]:
            gap = float(P.loc[(m, "retail"), "commission_twd"]) - row["commission_twd"]
            row[f"breakeven_x_{m.lower()}"] = gap / (rate * SPLIT) / K
        rows.append(row)
    out = pd.DataFrame(rows)
    out["bank_total_util100_twd"] = out["commission_twd"] + out["sbl_bank_util100_twd"].fillna(0)
    out["avg_holding_over_capital"] = out["avg_holding_twd"] / K
    out["capital_twd"], out["sbl_rate_pct"] = K, 100 * rate
    out.to_csv(OUT / "bank_revenue.csv", index=False)
    print(out.round(2).T.to_string())


if __name__ == "__main__":
    main()
