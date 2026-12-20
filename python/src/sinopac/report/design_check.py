"""產品設計與投資人教育的補充試算。只讀倉庫內既有資料，不呼叫模型 API。輸出 design_check.csv（長表：model, block, metric, value）。

A 核心帳戶：散戶人設帳戶的閒置現金若放進 0050。
  floor_*   只動用「全年從未動用的現金」（每戶全年最低現金），期初一次買進 0050 持有到期末；不影響原交易。
  sweep_*   上限情境：每日全部閒置現金都以 0050 當日總報酬計息，不計進出成本（無摩擦）。
B 稅差：同樣的賣出金額若為 ETF（證交稅千分之一，股票千分之三），每戶少付的證交稅。
C 互抵上限：假設帳戶的買賣都以同一檔標的表達，同戶同日買賣相抵、再跨戶相抵後可免去的成交金額占比（買賣兩邊都算）。
  另列個股層級把兩模型三組共 120 戶視為同一家客戶時的可互抵占比（口徑同 netting_check.py）。
D 事後報酬：賣出的獲利股、賣出日續抱的虧損股，以及加碼、新買進之後 20 與 60 個交易日的報酬（未調整除權息的收盤價），
  先逐戶平均再取組平均；ex0050 為扣除同期間 0050 價格報酬。事後視窗不足者剔除。
"""
from sinopac.paths import REPORT_RESULTS
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.dont_write_bytecode = True
from sinopac.report import netting_check as nc  # noqa: E402
from sinopac.report import product_check as pc  # noqa: E402

OUT = REPORT_RESULTS
ROOT = pc.ROOT
RATE_STOCK, RATE_ETF, SPLIT = 0.003, 0.001, 0.5


def etf_total_return() -> pd.Series:
    d = pd.read_parquet(pc.TEJ / "etf_0050_daily.parquet")
    d["date"] = pd.to_datetime(d["date"])
    d["close"] = d["close"].astype(float)
    d = d[d["date"] >= "2025-11-26"].set_index("date")
    div = pd.read_parquet(pc.TEJ / "etf_0050_cash_dividends.parquet")
    dv = pd.Series(0.0, index=d.index)
    for _, e in div.iterrows():
        dv.loc[pd.Timestamp(e.ex_date)] += float(e.cash_per_share)
    r = (d["close"] + dv) / d["close"].shift(1) - 1
    return r.fillna(0.0), d["close"]


def mdd(v: pd.Series) -> float:
    return float((v / v.cummax() - 1).min())


def main() -> None:
    rows = []
    put = lambda m, b, k, v: rows.append({"model": m, "block": b, "metric": k, "value": float(v)})  # noqa: E731
    r50, c50 = etf_total_return()
    vcd = pd.read_csv(OUT / "value_curves_daily.csv", parse_dates=["date"]).set_index("date")
    hold_nav = vcd["hold_0050"]
    rate = pc.sbl_rate()
    px = pd.read_parquet(ROOT / "data/metadata/market/daily_prices.parquet", columns=["date", "ticker", "close"])
    px["date"] = pd.to_datetime(px["date"])
    px["close"] = px["close"].astype(float)
    close = px.pivot_table(index="date", columns="ticker", values="close", aggfunc="last").sort_index()
    fwd = {h: close.shift(-h) / close - 1 for h in (20, 60)}
    f50 = {h: c50.shift(-h) / c50 - 1 for h in (20, 60)}
    dates = close.index
    prev_date = pd.Series(dates[:-1], index=dates[1:])
    all_trades = []
    for key, m in [("sol", "Sol"), ("terra", "Terra")]:
        tag = f"cli_{key}_high"
        t = pd.read_csv(pc.RR / tag / "trades.csv", dtype={"ticker": str})
        t["date"] = pd.to_datetime(t["settlement_date"].astype(str))
        t["group"] = t["account_id"].str.split("-").str[0]
        for c in ["gross_amount", "commission", "tax", "realized_pnl_delta"]:
            t[c.replace("_amount", "").replace("_delta", "") + "_twd"] = t[c] / 1e4
        all_trades.append(t.assign(account_id=m + "_" + t["account_id"]))
        a = pd.read_parquet(pc.RR / f"{tag}_daily_accounts.parquet")
        a["date"] = pd.to_datetime(a["date"])
        a = a[a["group"] == "retail"]
        pos = pd.read_parquet(pc.RR / f"{tag}_daily_positions.parquet")
        pos["date"] = pd.to_datetime(pos["date"])
        pos["ticker"] = pos["ticker"].astype(str)
        pos = pos[pos["agent_id"].str.startswith("retail")]
        tr = t[t["group"] == "retail"]

        # ---- A 核心帳戶
        res = []
        for aid, g in a.groupby("agent_id"):
            g = g.set_index("date").sort_index()
            k, v, cash = g["initial_capital_twd"].iloc[0], g["account_value_twd"], g["cash_twd"]
            floor = cash.min()
            v_floor = v + floor * (hold_nav.reindex(v.index) - 1)
            x, xs = 0.0, []
            for dt in v.index:
                x = x * (1 + r50.loc[dt]) + (cash.shift(1).loc[dt] * r50.loc[dt] if dt != v.index[0] else 0.0)
                xs.append(x)
            v_sweep = v + pd.Series(xs, index=v.index)
            res.append({"k": k, "floor_share": floor / k, "idle_share": cash.mean() / k,
                        "ret": v.iloc[-1] / k - 1, "mdd": mdd(v),
                        "floor_ret": v_floor.iloc[-1] / k - 1, "floor_mdd": mdd(v_floor),
                        "sweep_ret": v_sweep.iloc[-1] / k - 1, "sweep_mdd": mdd(v_sweep),
                        "floor_twd": floor,
                        "floor_bank_comm": floor * pc.FEE / (1 + pc.FEE),
                        "floor_bank_sbl": floor * float((hold_nav).mean()) * rate * SPLIT,
                        "sweep_base_twd": float((cash + pd.Series(xs, index=v.index)).mean())})
        R = pd.DataFrame(res)
        for c in ["floor_share", "idle_share", "ret", "mdd", "floor_ret", "floor_mdd", "sweep_ret", "sweep_mdd"]:
            put(m, "A", c + "_pct", 100 * R[c].mean())
        put(m, "A", "floor_share_median_pct", 100 * R["floor_share"].median())
        put(m, "A", "floor_twd", R["floor_twd"].mean())
        put(m, "A", "floor_bank_comm_twd", R["floor_bank_comm"].mean())
        put(m, "A", "floor_bank_sbl_twd", R["floor_bank_sbl"].mean())
        put(m, "A", "sweep_base_twd", R["sweep_base_twd"].mean())
        put(m, "A", "sweep_bank_sbl_twd", R["sweep_base_twd"].mean() * rate * SPLIT)
        put(m, "A", "n_floor_ret_gt_actual", int((R["floor_ret"] > R["ret"]).sum()))

        # ---- B 稅差
        tax = tr.groupby("account_id")["tax_twd"].sum().mean()
        put(m, "B", "tax_twd", tax)
        put(m, "B", "tax_saving_if_etf_twd", tax * (1 - RATE_ETF / RATE_STOCK))
        put(m, "B", "commission_twd", tr.groupby("account_id")["commission_twd"].sum().mean())

        # ---- C 同一標的下的互抵上限
        buy = tr["side"] == "BUY"
        ad = tr.assign(b=np.where(buy, tr["gross_twd"], 0.0), s=np.where(~buy, tr["gross_twd"], 0.0)) \
               .groupby(["account_id", "date"])[["b", "s"]].sum()
        total = float((ad["b"] + ad["s"]).sum())
        own = float(np.minimum(ad["b"], ad["s"]).sum())
        net = (ad["b"] - ad["s"]).rename("n").reset_index()
        day = net.assign(p=net["n"].clip(lower=0), q=(-net["n"]).clip(lower=0)).groupby("date")[["p", "q"]].sum()
        cross = float(np.minimum(day["p"], day["q"]).sum())
        put(m, "C", "single_own_netting_pct", 100 * 2 * own / total)
        put(m, "C", "single_cross_netting_pct", 100 * 2 * cross / total)
        put(m, "C", "single_total_netting_pct", 100 * 2 * (own + cross) / total)
        put(m, "C", "tax_on_own_netting_twd", own * RATE_STOCK / tr["account_id"].nunique())

        # ---- D 事後報酬
        tr = tr.assign(ticker=tr["ticker"].astype(str))
        def fw(df, h):
            idx = close.index.get_indexer(df["date"])
            col = close.columns.get_indexer(df["ticker"])
            ok = (idx >= 0) & (col >= 0)
            out = np.full(len(df), np.nan)
            out[ok] = fwd[h].to_numpy()[idx[ok], col[ok]]
            return out, f50[h].reindex(df["date"]).to_numpy()
        sells = tr[tr["side"] == "SELL"]
        sell_days = sells[["account_id", "date"]].drop_duplicates().rename(columns={"account_id": "agent_id"})
        paper = pos.merge(sell_days, on=["agent_id", "date"])
        paper = paper.assign(account_id=paper["agent_id"])
        sets = {"sold_winner": sells[sells["realized_pnl_twd"] > 0], "sold_loser": sells[sells["realized_pnl_twd"] < 0],
                "paper_loser": paper[paper["close_twd"] < paper["average_cost_twd"]],
                "paper_winner": paper[paper["close_twd"] > paper["average_cost_twd"]]}
        buys = tr[tr["side"] == "BUY"].copy()
        buys["prev"] = buys["date"].map(prev_date)
        held = pos[["agent_id", "date", "ticker"]].rename(columns={"agent_id": "account_id", "date": "prev"}).assign(held=1)
        buys = buys.merge(held, on=["account_id", "prev", "ticker"], how="left")
        sets["buy_add"] = buys[buys["held"] == 1]
        sets["buy_new"] = buys[buys["held"].isna()]
        for name, df in sets.items():
            put(m, "D", f"{name}_n", len(df))
            for h in (20, 60):
                f, b = fw(df, h)
                d2 = pd.DataFrame({"acct": df["account_id"].to_numpy(), "f": f, "x": f - b}).dropna()
                d2 = d2[d2["f"].between(-0.6, 1.5)]
                per = d2.groupby("acct")[["f", "x"]].mean()
                put(m, "D", f"{name}_fwd{h}_pct", 100 * per["f"].mean())
                put(m, "D", f"{name}_fwd{h}_ex0050_pct", 100 * per["x"].mean())
                put(m, "D", f"{name}_fwd{h}_n_used", len(d2))

    # ---- C2 個股層級：120 戶視為同一家客戶
    T = pd.concat(all_trades, ignore_index=True)
    g = nc.group_row(T)
    put("Pooled120", "C", "stock_netting_amount_share_pct", g["netting_amount_share_pct"])
    for mlab in ["Sol", "Terra"]:
        g = nc.group_row(T[T["account_id"].str.startswith(mlab)])
        put(mlab, "C", "stock_netting_all_groups_pct", g["netting_amount_share_pct"])
    out = pd.DataFrame(rows)
    out.to_csv(OUT / "design_check.csv", index=False)
    w = out.pivot_table(index=["block", "metric"], columns="model", values="value", sort=False)
    print(w.round(2).to_string())


if __name__ == "__main__":
    main()
