"""報告表 3 的探索性迴歸：戶層級指標對人設與模型的 OLS。

每戶指標 = 常數 + demographic + retail + Terra + Terra×demographic + Terra×retail
基準組為 Sol 的 neutral。標準誤採 HC3 異質變異穩健估計（MacKinnon and White, 1985；
Long and Ervin, 2000）。缺值戶直接剔除，不補零；各欄有效戶數分別列出。
只讀取 results 的既有戶層級結果，不呼叫任何模型 API。

執行：python -m sinopac.report.regression_table
輸出：results/report/regression_table.csv（長表）與 regression_table_wide.csv（報告用）
"""
from sinopac.paths import REPO_ROOT, REPORT_RESULTS
from pathlib import Path

import numpy as np
import pandas as pd
import statsmodels.formula.api as smf

ROOT = REPO_ROOT
RES = ROOT / "results"
OUT = REPORT_RESULTS

MODELS = {"sol": "Sol", "terra": "Terra"}
TERMS = [
    ("Intercept", "常數"),
    ("demographic", "人口背景"),
    ("retail", "散戶人設"),
    ("terra", "Terra"),
    ("terra:demographic", "Terra×人口背景"),
    ("terra:retail", "Terra×散戶人設"),
]


def load() -> pd.DataFrame:
    frames = []
    for key, label in MODELS.items():
        am = pd.read_csv(RES / f"cli_{key}_high" / "agent_metrics.csv")[
            ["agent_id", "group", "agent_number", "disposition_diff"]
        ]
        mx = pd.read_csv(RES / "lottery_max" / f"cli_{key}_high" / "agents.csv")[
            ["agent_id", "max1_excess_rank"]
        ]
        df = am.merge(mx, on="agent_id", how="outer", validate="one_to_one")
        df["model"] = label
        frames.append(df)
    df = pd.concat(frames, ignore_index=True)
    # 比率轉為百分點，排名轉為百分位點；缺值保留 NaN
    df["de_pp"] = df["disposition_diff"] * 100
    df["max_pctpt"] = df["max1_excess_rank"] * 100
    df["demographic"] = (df["group"] == "demographic").astype(int)
    df["retail"] = (df["group"] == "retail").astype(int)
    df["terra"] = (df["model"] == "Terra").astype(int)
    return df


def fit(df: pd.DataFrame, y: str):
    d = df.dropna(subset=[y])
    res = smf.ols(
        f"{y} ~ demographic + retail + terra + terra:demographic + terra:retail", data=d
    ).fit(cov_type="HC3")
    return res, d


def stars(p: float) -> str:
    return "***" if p < 0.01 else "**" if p < 0.05 else "*" if p < 0.10 else ""


def main() -> None:
    df = load()
    rows, wide = [], {}
    specs = [("de_pp", "處分賣出率差（百分點）"), ("max_pctpt", "MAX 超額排名（百分位點）")]
    for y, ylabel in specs:
        res, d = fit(df, y)
        col = {}
        for term, label in TERMS:
            b, se, p = res.params[term], res.bse[term], res.pvalues[term]
            rows.append(dict(dep=y, term=term, label=label, coef=b, se_hc3=se,
                             t=res.tvalues[term], p=p))
            col[label] = f"{b:.2f}{stars(p)}"
            col[label + "_se"] = f"({se:.2f})"
        # 合成效果：Terra 的散戶−無人設 = retail + terra:retail
        lin = res.t_test("retail + terra:retail = 0")
        comb_b = float(np.squeeze(lin.effect))
        comb_se = float(np.squeeze(lin.sd))
        comb_p = float(np.squeeze(lin.pvalue))
        rows.append(dict(dep=y, term="retail+terra:retail", label="Terra 散戶−無人設",
                         coef=comb_b, se_hc3=comb_se, t=comb_b / comb_se, p=comb_p))
        col["Terra 散戶−無人設"] = f"{comb_b:.2f}{stars(comb_p)}"
        col["Terra 散戶−無人設_se"] = f"({comb_se:.2f})"
        n_by = d.groupby(["model", "group"]).size()
        col["N"] = str(int(res.nobs))
        col["R2"] = f"{res.rsquared:.3f}"
        col["adjR2"] = f"{res.rsquared_adj:.3f}"
        col["n_by_cell"] = "; ".join(f"{m}-{g}={n}" for (m, g), n in n_by.items())
        rows.append(dict(dep=y, term="N", label="N", coef=res.nobs))
        rows.append(dict(dep=y, term="R2", label="R²", coef=res.rsquared))
        rows.append(dict(dep=y, term="adjR2", label="調整後R²", coef=res.rsquared_adj))
        wide[ylabel] = col
    pd.DataFrame(rows).to_csv(OUT / "regression_table.csv", index=False)
    pd.DataFrame(wide).to_csv(OUT / "regression_table_wide.csv")
    print(pd.DataFrame(wide).to_string())


if __name__ == "__main__":
    main()
