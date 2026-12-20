"""DCA 與 AI 投資的價值曲線、年化波動、報酬波動比與投入部位 IRR。只讀倉庫內既有資料，不呼叫模型 API。

產出（皆在 results/report/）：
- value_curves_daily.csv：每日淨值（期初本金＝1）。欄位 date, sol_retail, terra_retail, hold_0050, dca_0050。
  sol_retail／terra_retail 為該組 20 戶「當日帳戶總值 ÷ 期初本金」的等權平均；
  hold_0050／dca_0050 沿用 product_check.py 的 etf_paths 規則（T+1 成交日或每月第一個交易日以 VWAP×(1+0.1425%) 買進、
  除息日取得應收股利、發放日轉為現金、未發放應收股利計入資產），輸出整條序列。
- value_curves.csv：長表，每列一條路徑（兩模型×三人設，另加 hold_0050、dca_0050）。欄位與單位：
  path                    路徑代號（Sol_retail、hold_0050 等）
  model, group            模型（Sol／Terra／0050）與人設（neutral／demographic／retail；0050 為 hold／dca）
  n                       戶數（0050 路徑為 1）
  total_return_pct        期間報酬（%）：期末帳戶總值 ÷ 期初本金 − 1；先逐戶算再取組平均（同 product_check）
  total_return_median_pct 同上，組中位數
  max_drawdown_pct        最大回撤（%）：逐戶以每日帳戶總值計算 min(v / 累積最高 − 1)，再取組平均（同 product_check）
  ann_vol_pct             年化波動（%）：每日帳戶總值日報酬的樣本標準差（ddof=1）× sqrt(252)，逐戶算再取組平均
  return_over_vol         報酬波動比：期間報酬 ÷ 年化波動（兩者皆為小數，比值無單位），逐戶算再取組平均；未扣無風險利率
  return_over_vol_median  同上，組中位數
  irr_pct                 投入部位的年化內部報酬率（%，XIRR，實際日期、365 日計），逐戶算再取有效戶的平均
  irr_median_pct          同上，有效戶中位數
  irr_n_valid             求得 IRR 的戶數（irr_pct、irr_median_pct 只用這些戶）
  irr_n_multiroot         NPV 在 −99.99%～10^6% 間變號超過一次（可能多解）的戶數；這些戶取最低的根並計入有效戶
  irr_n_over_cap          IRR 高於 10^6% 的戶數（例如數日內買賣即獲利、年化後爆量），不計入平均與中位數，也不補值
  irr_n_undefined         現金流沒有正負兩向、IRR 無定義的戶數（從未持股者屬此類），不補零
  irr_pooled_pct          組內 20 戶的現金流按日期加總後算出的單一 XIRR（%，金額加權，大本金帳戶權重較高）；
                          不受個別短持有帳戶極端值影響，0050 路徑等於 irr_pct
  avg_stock_share_pct     平均持股比重（%）：每日（持股市值 ÷ 帳戶總值）的時間平均，逐戶算再取組平均；
                          0050 路徑以 0050 市值 ÷ 路徑淨值計算（未發放應收股利不算持股）
  avg_invested_cost_pct   僅 0050 路徑：每日「累計買進成本（含手續費）÷ 本金」的時間平均（%），帳戶組別留空

IRR 定義（投入股票部位的現金流，投資人觀點）：
- 帳戶組別：每日現金流 = net_trade_cash_twd + dividend_cash_twd（daily_accounts）。前者為當日賣出淨收入
  （扣手續費與證交稅）減買進支出（含手續費），後者為當日實際入帳的現金股利。帳戶沒有外部入出金，
  經核對每日現金變動與這兩欄之和的差距最大 < 1e-9 元；net_trade_cash_twd 與 trades.csv 的 net_cash_delta／10,000
  按（帳戶、成交日）加總逐筆相等（腳本內以 assert 檢查）。終值為 2026-11-26 的持股市值 + 已除息未發放的應收股利。
  帳戶從未持股者 IRR 無定義，不補零（本輪 120 戶都有成交，故不會出現）。
- 0050 路徑：買進日現金流為負（買進金額含手續費），股利發放日為正，2026-11-26 的 0050 市值 + 未發放應收股利為正的終值。
- 求解：NPV(r) = Σ CF_i / (1+r)^((d_i − d_0)/365)，在 r ∈ (−99.99%, 10^6%) 以 Brent 法求根，找不到變號則記為無效。
限制：
- IRR 只衡量實際投入股票的資金，閒置現金不在分母，因此與「以全部本金為分母的期間報酬」不可直接比較；
  持股期間很短的帳戶年化後數值會很極端，組平均易受少數戶左右，應同時看中位數。
- 股利以日帳的 dividend_cash_twd（模擬帳本實際入帳金額）認定，未自行比對 TEJ 除權息資料；
  README 記載 3303 有重複股利應收事件等公司事件原始資料問題，本檔沿用原帳，不做事後更正。
- 未扣無風險利率：倉庫內沒有台灣無風險利率資料。

驗證（執行時列印）：hold／dca 的期間報酬與最大回撤須與 product_check.etf_paths() 完全相同；六組 total_return_pct、
max_drawdown_pct 須與 product_check.csv 相差 < 0.01；逐戶期末報酬須與 agent_metrics.csv 的 total_return 一致。

執行：python -m sinopac.report.value_curves
"""
from sinopac.plotting import use_cjk_font
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.dates as mdates
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
from matplotlib import font_manager
from scipy.optimize import brentq

ROOT = REPO_ROOT
RR = ROOT / "data" / "run_records"
TEJ = ROOT / "data" / "metadata" / "tej"
RES = ROOT / "results"
OUT = REPORT_RESULTS
from sinopac.report import product_check as pc  # noqa: E402  只借用 mdd、FEE 與 etf_paths（驗證用），不修改該檔

END = pd.Timestamp("2026-11-26")
GROUPS = ["neutral", "demographic", "retail"]
MODELS = [("sol", "Sol"), ("terra", "Terra")]


# ---------- IRR ----------
def xirr(dates: pd.Series, cfs: pd.Series) -> tuple:
    """回傳 (irr, 狀態)。狀態：ok、multi（NPV 變號超過一次，取最低的根）、over_cap（根高於 10^6%）、undefined。"""
    cfs = np.asarray(cfs, dtype=float)
    t = (pd.to_datetime(pd.Series(dates)) - pd.to_datetime(pd.Series(dates)).min()).dt.days.to_numpy() / 365.0
    if not ((cfs < 0).any() and (cfs > 0).any()):
        return np.nan, "undefined"

    def npv(r):
        return float(np.sum(cfs / np.power(1.0 + r, t)))

    grid = np.concatenate([np.linspace(-0.9999, 1.0, 400), np.logspace(0.0, 4.0, 400)[1:]])
    vals = np.array([npv(r) for r in grid])
    sign = np.sign(vals)
    flips = np.where(sign[:-1] * sign[1:] < 0)[0]
    if len(flips) == 0:
        return np.nan, ("over_cap" if vals[-1] > 0 else "undefined")
    i = flips[0]
    return brentq(npv, grid[i], grid[i + 1], xtol=1e-12, maxiter=500), ("multi" if len(flips) > 1 else "ok")


# ---------- 帳戶 ----------
def load_accounts(key: str) -> pd.DataFrame:
    a = pd.read_parquet(RR / f"cli_{key}_high_daily_accounts.parquet")
    a["date"] = pd.to_datetime(a["date"])
    a = a.sort_values(["agent_id", "date"]).reset_index(drop=True)
    # 交叉核對：每日現金變動 = 交易淨現金 + 股利現金；交易淨現金 = trades.csv net_cash_delta / 1e4
    dc = a.groupby("agent_id")["cash_twd"].diff()
    res = (dc - a["net_trade_cash_twd"] - a["dividend_cash_twd"]).dropna()
    assert res.abs().max() < 0.01, "現金變動無法以交易與股利解釋"
    t = pd.read_csv(RR / f"cli_{key}_high" / "trades.csv")
    t["date"] = pd.to_datetime(t["settlement_date"].astype(str))
    tc = t.groupby(["account_id", "date"])["net_cash_delta"].sum() / 1e4
    m = a.set_index(["agent_id", "date"])["net_trade_cash_twd"]
    j = pd.concat([tc.rename("t"), m.rename("a")], axis=1).fillna(0.0)
    assert (j["t"] - j["a"]).abs().max() < 0.01, "trades.csv 與日帳交易現金不一致"
    return a


def account_metrics(a: pd.DataFrame) -> pd.DataFrame:
    rows = []
    for aid, g in a.groupby("agent_id"):
        v = g["account_value_twd"].to_numpy()
        cap = g["initial_capital_twd"].iloc[0]
        tr = v[-1] / cap - 1
        r = pd.Series(v).pct_change().dropna()
        vol = r.std(ddof=1) * np.sqrt(252)
        cf = g["net_trade_cash_twd"] + g["dividend_cash_twd"]
        last = g.iloc[-1]
        assert last["date"] == END
        cf = cf.copy()
        cf.iloc[-1] += last["holdings_value_twd"] + last["receivable_twd"]
        mask = cf != 0
        irr, status = xirr(g.loc[mask, "date"], cf[mask]) if g["n_buys"].sum() > 0 else (np.nan, "undefined")
        rows.append({
            "agent_id": aid, "group": g["group"].iloc[0], "total_return": tr,
            "max_drawdown": pc.mdd(pd.Series(v)), "ann_vol": vol,
            "return_over_vol": tr / vol if vol > 0 else np.nan,
            "irr": irr, "irr_status": status, "cf": pd.Series(cf.to_numpy(), index=g["date"]),
            "stock_share": float((g["holdings_value_twd"] / g["account_value_twd"]).mean()),
        })
    return pd.DataFrame(rows)


# ---------- 0050 ----------
def etf_series() -> dict:
    """與 product_check.etf_paths 的 run() 逐行相同，另輸出整條序列與現金流。"""
    d = pd.read_parquet(TEJ / "etf_0050_daily.parquet")
    d["date"] = pd.to_datetime(d["date"])
    for c in ["close", "vwap"]:
        d[c] = d[c].astype(float)
    d = d[d["date"] >= "2025-11-26"].set_index("date")
    div = pd.read_parquet(TEJ / "etf_0050_cash_dividends.parquet")
    div["ex_date"] = pd.to_datetime(div["ex_date"])
    div["payment_date"] = pd.to_datetime(div["payment_date"])
    div["cash_per_share"] = div["cash_per_share"].astype(float)

    def run(buys: dict) -> dict:
        cash, sh, vals, entitled = 1.0, 0.0, [], {}
        stock, cost, cflows = [], [], []
        cum = 0.0
        for dt, row in d.iterrows():
            cf = 0.0
            for _, e in div.iterrows():
                if dt == e.ex_date:
                    entitled[e.payment_date] = entitled.get(e.payment_date, 0.0) + sh * e.cash_per_share
            if dt in buys:
                sh += buys[dt] / (row.vwap * (1 + pc.FEE))
                cash -= buys[dt]
                cum += buys[dt]
                cf -= buys[dt]
            paid = entitled.pop(dt, 0.0)
            cash += paid
            cf += paid
            vals.append(cash + sh * row.close + sum(entitled.values()))
            stock.append(sh * row.close)
            cost.append(cum)
            cflows.append(cf)
        idx = d.index
        v = pd.Series(vals, index=idx)
        cfs = pd.Series(cflows, index=idx)
        cfs.iloc[-1] += sh * d["close"].iloc[-1] + sum(entitled.values())
        return {"v": v, "stock": pd.Series(stock, index=idx), "cost": pd.Series(cost, index=idx), "cf": cfs}

    first_trade = pd.Timestamp("2025-11-27")
    months = d.index.to_period("M")
    firsts = [d.index[months == p][0] for p in pd.period_range("2025-12", "2026-11", freq="M")]
    return {"hold_0050": run({first_trade: 1.0}), "dca_0050": run({f: 1 / 12 for f in firsts})}


def etf_metrics(p: dict) -> dict:
    v = p["v"]
    assert v.index[-1] == END
    tr = v.iloc[-1] - 1
    vol = v.pct_change().dropna().std(ddof=1) * np.sqrt(252)
    cf = p["cf"][p["cf"] != 0]
    irr, status = xirr(pd.Series(cf.index), cf.values)
    return {"total_return": tr, "max_drawdown": pc.mdd(v), "ann_vol": vol,
            "return_over_vol": tr / vol, "irr": irr, "irr_status": status,
            "stock_share": float((p["stock"] / v).mean()),
            "avg_invested_cost": float(p["cost"].mean())}


# ---------- 圖 ----------
def plot(daily: pd.DataFrame) -> Path:
    use_cjk_font()
    plt.rcParams.update({
        "font.size": 10, "font.weight": "normal",
        "axes.titleweight": "normal", "axes.labelweight": "normal", "axes.unicode_minus": True,
    })
    TEXT, MUTED, GRID = "#000000", "#666666", "#e6e6e6"
    spec = [
        ("hold_0050", "0050 一次買進", "#000000", (0, (1, 1.6)), 1.4),
        ("dca_0050", "0050 定期定額", "#8c8c8c", (0, (6, 1.8, 1, 1.8)), 1.3),
        ("sol_retail", "Sol 散戶人設", "#000000", "-", 1.3),
        ("terra_retail", "Terra 散戶人設", "#404040", (0, (4.5, 2)), 1.3),
    ]
    fig, ax = plt.subplots(figsize=(5.75, 3.2))
    x = pd.to_datetime(daily["date"])
    ax.axhline(1.0, color=MUTED, linewidth=0.7, zorder=1)
    for col, label, color, ls, lw in spec:
        ax.plot(x, daily[col], color=color, linestyle=ls, linewidth=lw, label=label, zorder=3)
    ax.set_ylabel("淨值（期初本金＝1）", color=TEXT)
    ax.xaxis.set_major_locator(mdates.MonthLocator(bymonth=[1, 3, 5, 7, 9, 11]))
    ax.xaxis.set_major_formatter(mdates.DateFormatter("%Y-%m"))
    ax.margins(x=0.01)
    ax.yaxis.grid(True, color=GRID, linewidth=0.6, zorder=0)
    ax.set_axisbelow(True)
    for s in ["top", "right"]:
        ax.spines[s].set_visible(False)
    for s in ["left", "bottom"]:
        ax.spines[s].set_color(MUTED)
    ax.tick_params(axis="both", colors=TEXT, labelsize=10, length=3, color=MUTED)
    ax.legend(loc="upper left", frameon=False, fontsize=10, handlelength=2.8,
              handletextpad=0.5, labelspacing=0.35, borderaxespad=0.2)
    fig.subplots_adjust(left=0.115, right=0.985, top=0.97, bottom=0.10)
    out = OUT / "fig3_value_curves.png"
    fig.savefig(out, dpi=600, facecolor="white")
    plt.close(fig)
    return out


def main() -> None:
    rows, curves, all_acc = [], {}, []
    for key, label in MODELS:
        a = load_accounts(key)
        acc = account_metrics(a)
        acc["model"] = label
        all_acc.append(acc)
        # 與 agent_metrics 的期末報酬核對
        am = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv").set_index("agent_id")["total_return"]
        diff = (acc.set_index("agent_id")["total_return"] - am).abs().max()
        print(f"{label}: 逐戶期末報酬 vs agent_metrics 最大差 {diff:.2e}")
        r = a[a["group"] == "retail"]
        curves[f"{key}_retail"] = (r["account_value_twd"] / r["initial_capital_twd"]).groupby(r["date"]).mean()
        for g in GROUPS:
            x = acc[acc["group"] == g]
            ok = x["irr"].dropna()
            pooled = pd.concat(list(x["cf"]), axis=1).sum(axis=1)
            pooled = pooled[pooled != 0]
            pirr, pstat = xirr(pd.Series(pooled.index), pooled.values)
            assert pstat == "ok"
            rows.append({
                "path": f"{label}_{g}", "model": label, "group": g, "n": len(x),
                "total_return_pct": 100 * x["total_return"].mean(),
                "total_return_median_pct": 100 * x["total_return"].median(),
                "max_drawdown_pct": 100 * x["max_drawdown"].mean(),
                "ann_vol_pct": 100 * x["ann_vol"].mean(),
                "return_over_vol": x["return_over_vol"].mean(),
                "return_over_vol_median": x["return_over_vol"].median(),
                "irr_pct": 100 * ok.mean(), "irr_median_pct": 100 * ok.median(),
                "irr_n_valid": len(ok), "irr_n_multiroot": int((x["irr_status"] == "multi").sum()),
                "irr_n_over_cap": int((x["irr_status"] == "over_cap").sum()),
                "irr_n_undefined": int((x["irr_status"] == "undefined").sum()),
                "irr_pooled_pct": 100 * pirr,
                "avg_stock_share_pct": 100 * x["stock_share"].mean(),
                "avg_invested_cost_pct": np.nan,
            })
    etf = etf_series()
    for name, p in etf.items():
        m = etf_metrics(p)
        rows.append({
            "path": name, "model": "0050", "group": name.split("_")[0], "n": 1,
            "total_return_pct": 100 * m["total_return"], "total_return_median_pct": 100 * m["total_return"],
            "max_drawdown_pct": 100 * m["max_drawdown"], "ann_vol_pct": 100 * m["ann_vol"],
            "return_over_vol": m["return_over_vol"], "return_over_vol_median": m["return_over_vol"],
            "irr_pct": 100 * m["irr"], "irr_median_pct": 100 * m["irr"],
            "irr_n_valid": int(np.isfinite(m["irr"])), "irr_n_multiroot": int(m["irr_status"] == "multi"),
            "irr_n_over_cap": int(m["irr_status"] == "over_cap"),
            "irr_n_undefined": int(m["irr_status"] == "undefined"),
            "irr_pooled_pct": 100 * m["irr"],
            "avg_stock_share_pct": 100 * m["stock_share"],
            "avg_invested_cost_pct": 100 * m["avg_invested_cost"],
        })
        curves[name] = p["v"]
    tab = pd.DataFrame(rows)
    tab.to_csv(OUT / "value_curves.csv", index=False)

    daily = pd.DataFrame(curves)[["sol_retail", "terra_retail", "hold_0050", "dca_0050"]]
    assert daily.notna().all().all() and len(daily) == 242
    daily.index.name = "date"
    daily = daily.reset_index()
    daily["date"] = daily["date"].dt.strftime("%Y-%m-%d")
    daily.to_csv(OUT / "value_curves_daily.csv", index=False)

    # ---------- 驗證 ----------
    ref = pc.etf_paths()
    h = tab.set_index("path")
    checks = [("hold_0050", "total_return_pct", 100 * ref["hold_return"]),
              ("hold_0050", "max_drawdown_pct", 100 * ref["hold_mdd"]),
              ("dca_0050", "total_return_pct", 100 * ref["dca_return"]),
              ("dca_0050", "max_drawdown_pct", 100 * ref["dca_mdd"])]
    pcc = pd.read_csv(OUT / "product_check.csv")
    for _, r in pcc.iterrows():
        for c in ["total_return_pct", "max_drawdown_pct"]:
            checks.append((f"{r['model']}_{r['group']}", c, r[c]))
    print("\n驗證（本檔 vs product_check）")
    bad = 0
    for path, col, want in checks:
        got = h.loc[path, col]
        ok = abs(got - want) < 0.01
        bad += not ok
        print(f"  {path:18s} {col:18s} 本檔 {got:9.4f}  對照 {want:9.4f}  {'相符' if ok else '不符'}")
    print("全部相符" if bad == 0 else f"{bad} 項不符")

    d = h.loc["dca_0050"]
    print(f"\ndca_0050：期間報酬 {d.total_return_pct:.2f}%，IRR {d.irr_pct:.2f}%，"
          f"平均持股比重 {d.avg_stock_share_pct:.2f}%，平均累計投入成本 {d.avg_invested_cost_pct:.2f}% 本金")
    with pd.option_context("display.width", 250, "display.max_columns", 40):
        print(tab.round(2).to_string(index=False))
    print(plot(daily))


if __name__ == "__main__":
    main()
