"""報告 5.2 與 5.3 使用的可核對數字：只讀倉庫內既有資料，不呼叫模型 API。

產出 results/report/product_check.csv，內容：
1. 各模型、人設的原帳（路徑 A）期末報酬、最大回撤、手續費、證交稅、同戶同日雙向成交日數；
2. 0050 期初全額持有與分 12 期定期定額兩條同本金對照；
3. 0050 借券成交量加權費率；
4. 情境試算：以期初本金為基礎的 0.30% 年費與借券分潤，對照原帳手續費。
5. MAX 新建倉與既有持股加碼兩個邊際摘要的組平均。

第 4 項是本文新增的透明算式，費率、出借比例與分潤比例皆為假設值，不是重播結果。
底稿中路徑 B／E（0050 影子與淨額化）的重播數字，倉庫內沒有對應程式與輸出，本檔不重算。

執行：python -m sinopac.report.product_check
"""
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
from pathlib import Path

import numpy as np
import pandas as pd

ROOT = REPO_ROOT
RR = ROOT / "data" / "run_records"
TEJ = ROOT / "data" / "metadata" / "tej"
RES = ROOT / "results"
OUT = REPORT_RESULTS

FEE = 0.001425          # 買進手續費率（模擬設定）
MGMT = 0.0030           # 假設管理費年率
SBL_UTIL = 0.10         # 假設出借比例
SBL_SHARE = 0.50        # 假設銀行分潤比例


def mdd(v: pd.Series) -> float:
    return float((v / v.cummax() - 1).min())


def account_rows() -> pd.DataFrame:
    rows = []
    for key, label in [("sol", "Sol"), ("terra", "Terra")]:
        t = pd.read_csv(RR / f"cli_{key}_high" / "trades.csv")
        t["group"] = t["account_id"].str.split("-").str[0]
        comm = t.groupby("account_id")[["commission", "tax"]].sum() / 1e4
        two_way = (t.groupby(["account_id", "settlement_date"])["side"].nunique() == 2)
        two_way = two_way.groupby("account_id").sum()
        daily = pd.read_parquet(RR / f"cli_{key}_high_daily_accounts.parquet").sort_values("date")
        dd = daily.groupby("agent_id")["account_value_twd"].apply(mdd)
        am = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv")
        mx = pd.read_csv(RES / "lottery_max" / f"cli_{key}_high" / "agents_full.csv")
        df = am[["agent_id", "group", "initial_capital_twd", "total_return",
                 "fees_to_capital", "mean_stock_share"]].copy()
        df["commission_twd"] = df["agent_id"].map(comm["commission"]).fillna(0.0)
        df["tax_twd"] = df["agent_id"].map(comm["tax"]).fillna(0.0)
        df["two_way_days"] = df["agent_id"].map(two_way).fillna(0).astype(float)
        df["max_drawdown"] = df["agent_id"].map(dd)
        df = df.merge(mx[["agent_id", "max1_new_position_excess_rank",
                          "max1_add_position_excess_rank"]], on="agent_id", how="left")
        df["mgmt_fee_on_capital"] = MGMT * df["initial_capital_twd"]
        df["model"] = label
        rows.append(df)
    return pd.concat(rows, ignore_index=True)


def etf_paths() -> dict:
    d = pd.read_parquet(TEJ / "etf_0050_daily.parquet")
    d["date"] = pd.to_datetime(d["date"])
    for c in ["close", "vwap"]:
        d[c] = d[c].astype(float)
    d = d[d["date"] >= "2025-11-26"].set_index("date")
    div = pd.read_parquet(TEJ / "etf_0050_cash_dividends.parquet")
    div["ex_date"] = pd.to_datetime(div["ex_date"])
    div["payment_date"] = pd.to_datetime(div["payment_date"])
    div["cash_per_share"] = div["cash_per_share"].astype(float)

    def run(buys: dict) -> tuple:
        cash, sh, vals, entitled = 1.0, 0.0, [], {}
        for dt, row in d.iterrows():
            for _, e in div.iterrows():
                if dt == e.ex_date:
                    entitled[e.payment_date] = entitled.get(e.payment_date, 0.0) + sh * e.cash_per_share
            if dt in buys:
                sh += buys[dt] / (row.vwap * (1 + FEE))
                cash -= buys[dt]
            cash += entitled.pop(dt, 0.0)
            # 已除息未付款的股利視為應收，計入資產
            vals.append(cash + sh * row.close + sum(entitled.values()))
        v = pd.Series(vals, index=d.index)
        return v.iloc[-1] - 1, mdd(v), float((v - cash).mean())

    first_trade = pd.Timestamp("2025-11-27")  # 第一個 T+1 成交日
    months = d.index.to_period("M")
    firsts = [d.index[months == p][0] for p in pd.period_range("2025-12", "2026-11", freq="M")]
    hold = run({first_trade: 1.0})
    dca = run({f: 1 / 12 for f in firsts})
    # 敏感度：首期改在第一個成交日（2025-11-27），其後 2025-12 至 2026-10 每月首個交易日
    alt = run({first_trade: 1 / 12, **{f: 1 / 12 for f in firsts[:11]}})
    return {"hold_return": hold[0], "hold_mdd": hold[1],
            "dca_return": dca[0], "dca_mdd": dca[1],
            "dca_alt_return": alt[0], "dca_alt_mdd": alt[1]}


CA_KIND = {  # (動作類型, 狀態, 註記關鍵字) -> 問題類別
    "dup_receivable": lambda r: r.action_type == "cash_dividend" and "payment_date is empty" in str(r.note),
    "refund_no_payment": lambda r: r.action_type == "capital_reduction" and "payment_date is empty" in str(r.note),
    "missing_ratio": lambda r: r.status == "UNHANDLED_MISSING_FIELD",
    "zero_entitlement": lambda r: r.status == "UNHANDLED_ZERO_ENTITLEMENT",
}


def ca_issues() -> pd.DataFrame:
    """帳本公司事件中需待查的列：依模型、股票與問題類別彙整筆數、戶數與金額占期初本金比率。"""
    out = []
    for key, label in [("sol", "Sol"), ("terra", "Terra")]:
        led = pd.read_csv(RR / f"cli_{key}_high" / "corporate_action_ledger.csv", dtype={"ticker": str})
        cap = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv").set_index("agent_id")["initial_capital_twd"]
        flag = led[(led.needs_review == 1) | (led.status != "APPLIED")].copy()
        flag["kind"] = flag.apply(lambda r: next(k for k, f in CA_KIND.items() if f(r)), axis=1)
        flag["amount_twd"] = flag["cash_entitlement"] / 1e4  # 帳本金額以萬分之一元記
        flag["pct_capital"] = 100 * flag["amount_twd"] / flag["account_id"].map(cap)
        g = flag.groupby(["ticker", "kind", "ex_date"]).agg(
            rows=("account_id", "size"), accounts=("account_id", "nunique"),
            amount_twd=("amount_twd", "sum"), pct_min=("pct_capital", "min"),
            pct_max=("pct_capital", "max")).reset_index()
        g["model"] = label
        g["model_flag_rows"] = len(flag)
        g["model_flag_accounts"] = flag["account_id"].nunique()
        out.append(g)
    return pd.concat(out, ignore_index=True)


def sbl_rate() -> float:
    s = pd.read_parquet(TEJ / "sbl_trades.parquet")
    s["date"] = pd.to_datetime(s["date"])
    s = s[(s["ticker"] == "0050") & (s["date"] >= "2025-11-26") & (s["date"] <= "2026-11-26")]
    return float((s["lots"] * s["fee_rate_pct"].astype(float)).sum() / s["lots"].sum() / 100)


def main() -> None:
    acc = account_rows()
    g = acc.groupby(["model", "group"]).agg(
        n=("agent_id", "size"),
        initial_capital_twd=("initial_capital_twd", "mean"),
        total_return_pct=("total_return", lambda x: 100 * x.mean()),
        max_drawdown_pct=("max_drawdown", lambda x: 100 * x.mean()),
        fees_to_capital_pct=("fees_to_capital", lambda x: 100 * x.mean()),
        stock_share_pct=("mean_stock_share", lambda x: 100 * x.mean()),
        commission_twd=("commission_twd", "mean"),
        tax_twd=("tax_twd", "mean"),
        two_way_days=("two_way_days", "mean"),
        max_new_pctpt=("max1_new_position_excess_rank", lambda x: 100 * x.mean()),
        n_max_new=("max1_new_position_excess_rank", "count"),
        max_add_pctpt=("max1_add_position_excess_rank", lambda x: 100 * x.mean()),
        n_max_add=("max1_add_position_excess_rank", "count"),
        mgmt_fee_on_capital=("mgmt_fee_on_capital", "mean"),
    ).reset_index()
    rate = sbl_rate()
    g["sbl_share_if_all_0050"] = rate * SBL_UTIL * SBL_SHARE * g["initial_capital_twd"]
    g["commission_over_mgmt_fee"] = g["commission_twd"] / g["mgmt_fee_on_capital"]
    etf = etf_paths()
    for k, v in etf.items():
        g[k + "_pct"] = 100 * v
    g["sbl_rate_pct"] = 100 * rate
    g.to_csv(OUT / "product_check.csv", index=False)
    ca = ca_issues()
    ca.to_csv(OUT / "ca_issues.csv", index=False)
    print(ca.to_string())
    with pd.option_context("display.width", 250, "display.max_columns", 40):
        print(g.round(2).T)


if __name__ == "__main__":
    main()
