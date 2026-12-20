"""各組交易行為敘述統計（附錄 D、表 9）。只讀倉庫內既有資料，不呼叫模型 API。

產出：results/report/desc_stats.csv，長表，每列為「模型 × 人設 × 指標」。欄位：
  model, group  模型（Sol／Terra）與人設（neutral／demographic／retail）
  metric        指標代號（見下）
  n             有效戶數
  mean, sd      組內帳戶的平均與樣本標準差（ddof=1）。只做敘述，不做檢定

指標皆先逐戶計算，再取組內平均與標準差：
  n_order_days            有下單的決策日數（agent_metrics.csv）
  n_buys, n_sells         買進、賣出的成交筆數（agent_metrics.csv）
  traded_value_to_capital 買賣成交總額 ÷ 期初本金（倍）
  stock_share_pct         每日持股市值 ÷ 帳戶總值的時間平均（%）
  mean_n_holdings         有持股日的平均持股檔數
  n_distinct_stocks_held  全年曾持有的不同股票數
  n_spells                部位數。部位指同一帳戶連續持有同一檔股票的期間，由每日持股檔
                          （daily_positions）找出：某檔股票在連續的估值日都有持股，算同一個部位
  spell_days              每個部位的平均持有日數（交易日）＝持股檔日 ÷ 部位數
  buys_per_spell          買進成交筆數 ÷ 部位數
  sells_per_spell         賣出成交筆數 ÷ 部位數
  total_return_pct        期末帳戶總值 ÷ 期初本金 − 1（%）

用途：解釋表中兩個容易引起疑問的地方。一是買進與賣出筆數不相等（同一部位可分多筆買進或賣出，
期末仍有未賣出的部位）；二是散戶人設組同時持有的檔數較多，但全年曾持有的股票較少（每個部位持有較久）。

驗證（執行時以 assert 檢查）：
- 每模型每人設 20 戶，各指標沒有缺值。
- 逐戶買進、賣出成交筆數與 trades.csv 相同；兩模型成交筆數合計為 13,888 與 4,784。
- 由每日持股檔算出的持股檔日，等於 agent_metrics 的「有持股日數 × 平均持股檔數」。
- 散戶人設組的期末報酬與 product_check.csv 相差 < 0.01，平均持股比重與 value_curves.csv 相差 < 0.01。

執行：python -m sinopac.report.desc_stats
"""
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
from pathlib import Path

import pandas as pd

ROOT = REPO_ROOT
RR = ROOT / "data" / "run_records"
RES = ROOT / "results"
OUT = REPORT_RESULTS

MODELS = [("sol", "Sol", 13888), ("terra", "Terra", 4784)]
GROUPS = ["neutral", "demographic", "retail"]
METRICS = ["n_order_days", "n_buys", "n_sells", "traded_value_to_capital", "stock_share_pct", "mean_n_holdings",
           "n_distinct_stocks_held", "n_spells", "spell_days", "buys_per_spell", "sells_per_spell", "total_return_pct"]


def spells(key: str, calendar: list) -> pd.DataFrame:
    """逐戶的部位數與持股檔日。"""
    p = pd.read_parquet(RR / f"cli_{key}_high_daily_positions.parquet")
    p["date"] = pd.to_datetime(p["date"])
    p = p[p["shares"] > 0].copy()
    p["k"] = p["date"].map({d: i for i, d in enumerate(calendar)})
    assert p["k"].notna().all()
    p = p.sort_values(["agent_id", "ticker", "k"])
    new = p.groupby(["agent_id", "ticker"])["k"].diff() != 1  # 前一個估值日沒有持股，即新部位
    return pd.DataFrame({"n_spells": new.groupby(p["agent_id"]).sum(), "stock_days": p.groupby("agent_id").size()})


def one_model(key: str, label: str, n_trades: int) -> pd.DataFrame:
    am = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv").set_index("agent_id")
    acc = pd.read_parquet(RR / f"cli_{key}_high_daily_accounts.parquet")
    calendar = sorted(pd.to_datetime(acc["date"]).unique())
    assert len(calendar) == 242

    # 成交筆數與 trades.csv 核對
    t = pd.read_csv(RR / f"cli_{key}_high" / "trades.csv")
    assert len(t) == n_trades == int(am["n_buys"].sum() + am["n_sells"].sum())
    cnt = t.groupby(["account_id", "side"]).size().unstack(fill_value=0).reindex(am.index).fillna(0)
    assert (cnt["BUY"] == am["n_buys"]).all() and (cnt["SELL"] == am["n_sells"]).all()

    sp = spells(key, calendar).reindex(am.index)
    assert sp.notna().all().all(), "有帳戶全年沒有持股"
    assert (sp["stock_days"] - am["n_days_with_holdings"] * am["mean_n_holdings"]).abs().max() < 1e-6

    x = pd.DataFrame({
        "group": am["group"],
        "n_order_days": am["n_order_days"],
        "n_buys": am["n_buys"],
        "n_sells": am["n_sells"],
        "traded_value_to_capital": am["traded_value_to_capital"],
        "stock_share_pct": 100 * am["mean_stock_share"],
        "mean_n_holdings": am["mean_n_holdings"],
        "n_distinct_stocks_held": am["n_distinct_stocks_held"],
        "n_spells": sp["n_spells"],
        "spell_days": sp["stock_days"] / sp["n_spells"],
        "buys_per_spell": am["n_buys"] / sp["n_spells"],
        "sells_per_spell": am["n_sells"] / sp["n_spells"],
        "total_return_pct": 100 * am["total_return"],
    })
    assert x.groupby("group").size().to_dict() == {g: 20 for g in GROUPS}
    assert x[METRICS].notna().all().all()
    rows = []
    for g in GROUPS:
        for m in METRICS:
            v = x.loc[x["group"] == g, m]
            rows.append({"model": label, "group": g, "metric": m, "n": int(v.notna().sum()),
                         "mean": v.mean(), "sd": v.std(ddof=1)})
    return pd.DataFrame(rows)


def main() -> None:
    tab = pd.concat([one_model(*m) for m in MODELS], ignore_index=True)

    # 與既有輸出核對（散戶人設組）
    h = tab.set_index(["model", "group", "metric"])["mean"]
    pcc = pd.read_csv(OUT / "product_check.csv").set_index(["model", "group"])
    vc = pd.read_csv(OUT / "value_curves.csv").set_index(["model", "group"])
    for label in ["Sol", "Terra"]:
        assert abs(h[(label, "retail", "total_return_pct")] - pcc.loc[(label, "retail"), "total_return_pct"]) < 0.01
        assert abs(h[(label, "retail", "stock_share_pct")] - vc.loc[(label, "retail"), "avg_stock_share_pct"]) < 0.01
    print("驗證：成交筆數、持股檔日、散戶人設組的期末報酬與持股比重皆與既有輸出相符")

    tab.to_csv(OUT / "desc_stats.csv", index=False)
    wide = tab.pivot_table(index=["model", "metric"], columns="group", values=["mean", "sd"], sort=False)
    with pd.option_context("display.width", 220, "display.max_columns", 20):
        print(wide.round(2).to_string())


if __name__ == "__main__":
    main()
