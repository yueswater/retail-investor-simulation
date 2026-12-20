"""0050 定期定額的扣款日敏感度（附錄 E、表 10）。只讀倉庫內既有資料，不呼叫模型 API。

正文的定期定額（value_curves.py 的 dca_0050）於每月首個交易日買進。本檔把扣款日換成每月 1 日至 28 日，
檢查「定期定額的期末報酬低於 AI 散戶」是否只是扣款日湊巧。

本金分 12 等份，買進日以當日 VWAP×(1+0.1425%) 成交。除息日按前一交易日收盤持股認列應收股利，
發放日轉為現金，未發放的應收股利計入資產。買進日依下列規則決定：
- 每月扣款日若非交易日，順延到下一個交易日。
- 第 1 次買進不得早於模擬的首個成交日 2025-11-27。扣款日為 27、28 日者因此自 2025 年 11 月起扣，
  其餘自 2025 年 12 月起扣，皆扣滿 12 次，最後一次不晚於期末 2026-11-26。
- 每月 1 日順延後即每月首個交易日，等於正文的設定。

產出：results/report/dca_schedule_check.csv，每列一種扣款日。欄位與單位：
  day_of_month        每月扣款日（1 至 28）
  first_buy, last_buy 第 1 次與第 12 次買進日
  total_return_pct    期末報酬（%）：期末淨值 ÷ 期初本金 − 1
  max_drawdown_pct    最大回撤（%）：min(每日淨值 ÷ 累積最高 − 1)
  irr_pct             投入部位的年化內部報酬率（%），定義同 value_curves.py
  n_buys_above_final  12 次買進中，成交價（VWAP）高於期末收盤價的次數

驗證（執行時以 assert 檢查）：day_of_month = 1 的期末報酬、最大回撤與 IRR 須與 value_curves 的
dca_0050 相同（差 < 1e-6）。

執行：python -m sinopac.report.dca_schedule_check
"""
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
import sys
from pathlib import Path

import pandas as pd

ROOT = REPO_ROOT
TEJ = ROOT / "data" / "metadata" / "tej"
OUT = REPORT_RESULTS
from sinopac.report import product_check as pc  # noqa: E402  借用 mdd 與 FEE
from sinopac.report import value_curves as vcm  # noqa: E402  借用 xirr

FIRST_OK = pd.Timestamp("2025-11-27")  # 模擬的首個成交日
END = pd.Timestamp("2026-11-26")
N_BUYS = 12


def load() -> tuple:
    d = pd.read_parquet(TEJ / "etf_0050_daily.parquet")
    d["date"] = pd.to_datetime(d["date"])
    for c in ["close", "vwap"]:
        d[c] = d[c].astype(float)
    d = d[d["date"] >= "2025-11-26"].set_index("date")
    assert d.index[-1] == END and len(d) == 242
    div = pd.read_parquet(TEJ / "etf_0050_cash_dividends.parquet")
    div["ex_date"] = pd.to_datetime(div["ex_date"])
    div["payment_date"] = pd.to_datetime(div["payment_date"])
    div["cash_per_share"] = div["cash_per_share"].astype(float)
    return d, div


def schedule(d: pd.DataFrame, dom: int) -> list:
    """每月 dom 日（非交易日順延）買進，自首個成交日起扣滿 12 次。"""
    out = []
    for p in pd.period_range("2025-11", "2026-11", freq="M"):
        cand = d.index[d.index >= pd.Timestamp(year=p.year, month=p.month, day=dom)]
        if len(cand) == 0 or cand[0] < FIRST_OK:
            continue
        out.append(cand[0])
    out = out[:N_BUYS]
    assert len(out) == N_BUYS and len(set(out)) == N_BUYS, (dom, out)
    return out


def run(d: pd.DataFrame, div: pd.DataFrame, buys: dict) -> dict:
    """依前一交易日收盤持股計算股利，並逐日更新淨值與現金流。"""
    cash, sh, vals, entitled, cflows = 1.0, 0.0, [], {}, []
    for dt, row in d.iterrows():
        cf = 0.0
        for _, e in div.iterrows():
            if dt == e.ex_date:
                entitled[e.payment_date] = entitled.get(e.payment_date, 0.0) + sh * e.cash_per_share
        if dt in buys:
            sh += buys[dt] / (row.vwap * (1 + pc.FEE))
            cash -= buys[dt]
            cf -= buys[dt]
        paid = entitled.pop(dt, 0.0)
        cash += paid
        cf += paid
        vals.append(cash + sh * row.close + sum(entitled.values()))
        cflows.append(cf)
    v = pd.Series(vals, index=d.index)
    cfs = pd.Series(cflows, index=d.index)
    cfs.iloc[-1] += sh * d["close"].iloc[-1] + sum(entitled.values())
    cf = cfs[cfs != 0]
    irr, status = vcm.xirr(pd.Series(cf.index), cf.values)
    assert status == "ok", status
    return {"total_return_pct": 100 * (v.iloc[-1] - 1), "max_drawdown_pct": 100 * pc.mdd(v), "irr_pct": 100 * irr}


def main() -> None:
    d, div = load()
    final_close = float(d["close"].iloc[-1])
    rows = []
    for dom in range(1, 29):
        s = schedule(d, dom)
        r = run(d, div, {t: 1 / N_BUYS for t in s})
        rows.append({"day_of_month": dom, "first_buy": s[0].strftime("%Y-%m-%d"), "last_buy": s[-1].strftime("%Y-%m-%d"),
                     **r, "n_buys_above_final": int(sum(d.loc[t, "vwap"] > final_close for t in s))})
    tab = pd.DataFrame(rows)

    # 驗證：每月 1 日（順延）＝正文的每月首個交易日
    OUT.mkdir(parents=True, exist_ok=True)
    if (OUT / "value_curves.csv").exists():
        ref = pd.read_csv(OUT / "value_curves.csv").set_index("path").loc["dca_0050"]
    else:
        metrics = vcm.etf_metrics(vcm.etf_series()["dca_0050"])
        ref = {k + "_pct": metrics[k] * 100 for k in ("total_return", "max_drawdown", "irr")}
    base = tab.set_index("day_of_month").loc[1]
    for col, want in [("total_return_pct", ref["total_return_pct"]), ("max_drawdown_pct", ref["max_drawdown_pct"]),
                      ("irr_pct", ref["irr_pct"])]:
        assert abs(base[col] - want) < 1e-6, (col, base[col], want)
    print("驗證：每月 1 日的三項數字與 value_curves 的 dca_0050 相同")

    tab.to_csv(OUT / "dca_schedule_check.csv", index=False)
    with pd.option_context("display.width", 200):
        print(tab.round(2).to_string(index=False))
    print(f"期末報酬範圍 {tab.total_return_pct.min():.2f}% 至 {tab.total_return_pct.max():.2f}%；"
          f"IRR 範圍 {tab.irr_pct.min():.2f}% 至 {tab.irr_pct.max():.2f}%")


if __name__ == "__main__":
    main()
