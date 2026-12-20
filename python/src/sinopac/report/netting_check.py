"""零股併整張、跨戶買賣互抵（內部撮合）可省下的成交量與交易成本試算。只讀 trades.csv，不呼叫模型 API。

做法：每個模型×人設的 20 戶視為同一家銀行的客戶池，以原始成交紀錄 data/run_records/cli_*_high/trades.csv 計算。
成交日取 settlement_date（模擬以次一交易日 VWAP 成交的日期，與 product_check.py 的 two_way_days 口徑相同）。
同一成交日同一股票的所有成交價相同（模擬全部以當日 VWAP 成交，腳本內有 assert），故股數比例即金額比例。
金額欄位為銀行整數尺度，除以 10,000 為新台幣。

一、跨戶同日同股票買賣互抵：每個（成交日、股票）內，組內買進總股數 B、賣出總股數 S，可內部互抵股數 = min(B, S)。
    互抵部分的手續費與證交稅以 trades.csv 實際記錄金額按股數比例分攤：
    買方手續費 × min/B + 賣方手續費 × min/S；證交稅 = 賣方證交稅 × min/S。
    這是「互抵部分原本付給市場的費用」，不代表內部撮合必然免稅或免手續費，實際能省多少取決於法規與銀行收費設計。
二、零股併整張：每筆成交拆成整張部分（floor(股數/1000)×1000）與零股部分（股數 mod 1000）。
    每個（成交日、股票、方向）內加總組內零股部分 O，可湊成整張的股數 = floor(O/1000)×1000。
    送單筆數：「原始」= 成交筆數（模擬中一筆委託只對應一筆成交；股數非 1000 倍數的委託整筆標為 ODD，
    其中有些超過 999 股）；「拆腿」= 每筆成交若同時有整張與零股部分，計為兩筆（整張單＋零股單），
    對應實際交易所整股與零股分屬不同市場的情況；「併單後」= 每個（成交日、股票、方向）至多一筆整張單
    （整張部分合計加上零股湊成的整張 > 0 時）加至多一筆零股單（O mod 1000 > 0 時）。
三、同戶同日買賣皆有成交的日數：逐戶計算「同一成交日同時有 BUY 與 SELL 成交（不限股票）」的日數，取組平均，
    與 product_check.py 的 two_way_days 定義相同。

輸出 results/report/netting_check.csv，每列一個模型×人設，欄位與單位：
  model, group                     模型（Sol／Terra）、人設（neutral／demographic／retail）
  n_accounts                       戶數
  n_trades                         成交筆數（筆）
  traded_shares                    買賣成交股數合計（股，買賣兩邊相加）
  traded_amount_twd                成交金額合計（元，買賣兩邊相加，不含費用）
  commission_twd                   手續費合計（元）
  tax_twd                          證交稅合計（元）
  netting_shares                   可跨戶互抵股數 Σ min(B, S)（股，單邊計）
  netting_share_of_volume_pct      2 × netting_shares ÷ traded_shares（%）：可由內部撮合取代的成交量比重（買賣兩邊都算）
  netting_amount_twd               互抵部分的成交金額（元，買賣兩邊相加）
  netting_amount_share_pct         netting_amount_twd ÷ traded_amount_twd（%）
  netting_commission_twd           互抵部分原收手續費合計（元，買賣兩邊）
  netting_tax_twd                  互抵部分原收證交稅合計（元，僅賣方）
  netting_commission_per_acct_twd  上項 ÷ 戶數（元／戶，一年）
  netting_tax_per_acct_twd         上項 ÷ 戶數（元／戶，一年）
  netting_cost_per_acct_twd        兩者相加（元／戶，一年）
  netting_cost_share_pct           互抵部分手續費＋證交稅 ÷ 全部手續費＋證交稅（%）
  n_netting_day_tickers            B>0 且 S>0 的（成交日、股票）組數
  odd_trades                       含零股部分（股數 mod 1000 > 0）的成交筆數（筆）
  odd_shares                       零股部分股數合計（股）
  odd_to_round_shares              併單後可改以整張送出的股數 Σ floor(O/1000)×1000（股）
  odd_to_round_pct                 odd_to_round_shares ÷ odd_shares（%）
  orders_original                  原始送單筆數（= n_trades）
  orders_split_legs                拆成整張腿與零股腿後的送單筆數
  orders_after_merge               同日同股票同方向併單後的送單筆數
  odd_orders_before                零股腿筆數（= odd_trades）
  odd_orders_after                 併單後的零股單筆數
  two_way_days                     同戶同日買賣皆有成交的日數，組平均（日）

驗證（執行時列印）：two_way_days 須等於 product_check.csv；各組 n_trades 合計須等於 trades.csv 筆數
（README：Sol 13,888、Terra 4,784）。

執行：python -m sinopac.report.netting_check
"""
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
from pathlib import Path

import numpy as np
import pandas as pd

ROOT = REPO_ROOT
RR = ROOT / "data" / "run_records"
OUT = REPORT_RESULTS
GROUPS = ["neutral", "demographic", "retail"]
EXPECTED_TRADES = {"Sol": 13888, "Terra": 4784}


def group_row(t: pd.DataFrame) -> dict:
    t = t.copy()
    buy = t["side"] == "BUY"
    # 一、跨戶互抵
    agg = t.assign(
        b_sh=np.where(buy, t["shares"], 0), s_sh=np.where(~buy, t["shares"], 0),
        b_amt=np.where(buy, t["gross_twd"], 0.0), s_amt=np.where(~buy, t["gross_twd"], 0.0),
        b_com=np.where(buy, t["commission_twd"], 0.0), s_com=np.where(~buy, t["commission_twd"], 0.0),
        s_tax=np.where(~buy, t["tax_twd"], 0.0),
    ).groupby(["date", "ticker"])[["b_sh", "s_sh", "b_amt", "s_amt", "b_com", "s_com", "s_tax"]].sum()
    both = agg[(agg["b_sh"] > 0) & (agg["s_sh"] > 0)].copy()
    m = np.minimum(both["b_sh"], both["s_sh"])
    fb, fs = m / both["b_sh"], m / both["s_sh"]
    net_amt = float((both["b_amt"] * fb + both["s_amt"] * fs).sum())
    net_com = float((both["b_com"] * fb + both["s_com"] * fs).sum())
    net_tax = float((both["s_tax"] * fs).sum())

    # 二、零股併整張
    t["round_sh"] = t["shares"] // 1000 * 1000
    t["odd_sh"] = t["shares"] % 1000
    od = t.groupby(["date", "ticker", "side"]).agg(R=("round_sh", "sum"), O=("odd_sh", "sum"))
    lots = od["O"] // 1000 * 1000
    rem = od["O"] % 1000
    orders_after = int(((od["R"] + lots) > 0).sum() + (rem > 0).sum())

    # 三、同戶同日雙向
    tw = (t.groupby(["account_id", "date"])["side"].nunique() == 2).groupby("account_id").sum()
    accts = t["account_id"].unique()
    tw = tw.reindex(accts, fill_value=0)

    n = len(accts)
    vol_sh = int(t["shares"].sum())
    amt = float(t["gross_twd"].sum())
    com, tax = float(t["commission_twd"].sum()), float(t["tax_twd"].sum())
    odd_sh = int(t["odd_sh"].sum())
    return {
        "n_accounts": n, "n_trades": len(t), "traded_shares": vol_sh, "traded_amount_twd": amt,
        "commission_twd": com, "tax_twd": tax,
        "netting_shares": int(m.sum()),
        "netting_share_of_volume_pct": 100 * 2 * m.sum() / vol_sh,
        "netting_amount_twd": net_amt, "netting_amount_share_pct": 100 * net_amt / amt,
        "netting_commission_twd": net_com, "netting_tax_twd": net_tax,
        "netting_commission_per_acct_twd": net_com / n, "netting_tax_per_acct_twd": net_tax / n,
        "netting_cost_per_acct_twd": (net_com + net_tax) / n,
        "netting_cost_share_pct": 100 * (net_com + net_tax) / (com + tax),
        "n_netting_day_tickers": len(both),
        "odd_trades": int((t["odd_sh"] > 0).sum()), "odd_shares": odd_sh,
        "odd_to_round_shares": int(lots.sum()),
        "odd_to_round_pct": 100 * lots.sum() / odd_sh if odd_sh else np.nan,
        "orders_original": len(t),
        "orders_split_legs": int((t["round_sh"] > 0).sum() + (t["odd_sh"] > 0).sum()),
        "orders_after_merge": orders_after,
        "odd_orders_before": int((t["odd_sh"] > 0).sum()), "odd_orders_after": int((rem > 0).sum()),
        "two_way_days": float(tw.mean()),
    }


def main() -> None:
    rows = []
    for key, label in [("sol", "Sol"), ("terra", "Terra")]:
        t = pd.read_csv(RR / f"cli_{key}_high" / "trades.csv", dtype={"ticker": str})
        assert len(t) == EXPECTED_TRADES[label]
        t["date"] = pd.to_datetime(t["settlement_date"].astype(str))
        t["group"] = t["account_id"].str.split("-").str[0]
        assert set(t["group"]) == set(GROUPS)
        assert t.groupby(["date", "ticker"])["execution_price"].nunique().max() == 1
        assert (t["gross_amount"] == t["shares"] * t["execution_price"]).all()
        for c in ["gross_amount", "commission", "tax"]:
            t[c.replace("_amount", "") + "_twd"] = t[c] / 1e4
        for g in GROUPS:
            r = group_row(t[t["group"] == g])
            rows.append({"model": label, "group": g, **r})
    out = pd.DataFrame(rows)
    out.to_csv(OUT / "netting_check.csv", index=False)

    print("驗證")
    pcc = pd.read_csv(OUT / "product_check.csv").set_index(["model", "group"])["two_way_days"]
    for _, r in out.iterrows():
        want = pcc.loc[(r["model"], r["group"])]
        print(f"  {r['model']:5s} {r['group']:11s} two_way_days 本檔 {r['two_way_days']:.2f} "
              f"對照 {want:.2f} {'相符' if abs(r['two_way_days'] - want) < 1e-9 else '不符'}")
    for label, n in EXPECTED_TRADES.items():
        got = out.loc[out["model"] == label, "n_trades"].sum()
        print(f"  {label} 成交筆數合計 {got:,}（應為 {n:,}）{'相符' if got == n else '不符'}")
    with pd.option_context("display.width", 250, "display.max_columns", 40):
        print(out.round(2).T.to_string())


if __name__ == "__main__":
    main()
