# %% [markdown]
# # 除息日扣款試算
# 假設期初本金為 1，兩次各投入一半。第一天收盤價為 10，第二天除息 2。
# 為隔離股利效果，設定含手續費的每股買進成本為 10。

# %%
import pandas as pd

from sinopac.report.dca_schedule_check import pc, run

dates = pd.to_datetime(["2001-01-02", "2001-01-03", "2001-02-01", "2002-01-02"])
prices = pd.DataFrame({"close": [10, 8, 8, 10], "vwap": 10 / (1 + pc.FEE)}, index=dates)
dividends = pd.DataFrame(
    {"ex_date": [dates[1]], "payment_date": [dates[2]], "cash_per_share": [2]}
)

# %% [markdown]
# 只有第一筆買進的 0.05 股有權領取股利。期末持有 0.1 股及現金 0.1，報酬率為 10%。

# %%
metrics = run(prices, dividends, {dates[0]: 0.5, dates[1]: 0.5})
assert abs(metrics["total_return_pct"] - 10) < 1e-8
print(pd.Series(metrics).round(2).to_string())
