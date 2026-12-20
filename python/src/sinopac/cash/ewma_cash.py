"""Run python -m sinopac.cash.ewma_cash. One self-contained overlay per account.
Original cash is the shadow balance before ETF flows. All values use 1e-4 TWD.
No end date is supplied to the forecaster. Scenarios never share cash.
"""

import numpy as np
import pandas as pd
from sinopac.cash.idle_cash import OUT, UNIT, Book, cost, shares
from scipy.optimize import minimize_scalar
from scipy.signal import lfilter


def forecast(history):
    # Fit one-step squared error on expanding history, including both endpoints.
    h = history.astype(float) / history[0]

    def levels(a):
        return lfilter([a], [1, a - 1], h, zi=[1 - a])[0]

    def loss(a):
        return np.sum((levels(a)[:-1] - h[1:]) ** 2)

    mid = minimize_scalar(loss, bounds=(0, 1), method="bounded").x
    a = min([1.0, 0.0, mid], key=loss)
    return a, levels(a)[-1] * history[0]


def signals(cash, tails):
    n, m = cash.shape
    forecasts = np.zeros_like(cash, dtype=float)
    lambdas = np.zeros_like(forecasts)
    reserves = np.maximum.accumulate(np.maximum.accumulate(cash, axis=0) - cash, axis=0)
    budgets = np.zeros((len(tails), n, m), dtype=np.int64)
    alphas = np.zeros_like(budgets, dtype=float)
    forecasts[0] = cash[0]
    for i in range(1, n):
        lambdas[i], forecasts[i] = np.array([forecast(h) for h in cash[: i + 1].T]).T
        # Worst balance since each past forecast, observed only through this close.
        lows = np.minimum.accumulate(cash[i:0:-1], axis=0)[::-1]
        retention = np.minimum(1, lows / np.maximum(forecasts[:i], 1))
        alphas[:, i] = np.quantile(retention, tails, axis=0, method="linear")
        cap = np.maximum(0, np.minimum(forecasts[i], cash[i] - reserves[i]))
        budgets[:, i] = np.floor(alphas[:, i] * cap)
    return budgets, alphas, lambdas, forecasts, reserves


def lower_rank(cash, forecasts, reserves, tail):
    # A lower order statistic with a zero sentinel. Overlapping outcomes are
    # dependent: this rank is a risk setting, not a coverage guarantee.
    alpha = np.zeros_like(forecasts, dtype=float)
    for i in range(1, len(cash)):
        rank = int((i + 1) * tail)
        if rank:
            lows = np.minimum.accumulate(cash[i:0:-1], axis=0)[::-1]
            ratios = lows / np.maximum(forecasts[:i], 1)
            alpha[i] = np.minimum(1, np.partition(ratios, rank - 1, axis=0)[rank - 1])
    cap = np.maximum(0, np.minimum(forecasts, cash - reserves))
    return (alpha * cap).astype("int64"), alpha


def sale(q, p):
    gross = q * p
    fee = cost(q, p) - gross
    tax = (gross + 500 * UNIT) // (1000 * UNIT) * UNIT
    return gross - fee - tax, fee, tax


def redeem(held, p, need):
    lo = np.zeros_like(held)
    hi = np.where(need > 0, held, 0)
    while np.any(lo < hi):
        mid = (lo + hi) // 2
        enough = sale(mid, p)[0] >= need
        lo, hi = np.where(enough, lo, mid + 1), np.where(enough, mid, hi)
    return hi


def replay(b, budget, label, unwind=True):
    # Buy toward a total exposure target. Sell only to fund original purchases.
    # Conditional same-day VWAP netting is an execution assumption. A negative
    # cash balance after all sales measures external liquidity needed, at zero cost.
    q = np.zeros_like(b.initial)
    delta, earned, fees, taxes, peak, short, buys, sells, turnover, spent = [
        q.copy() for _ in range(10)
    ]
    queue = {}
    series = []
    nav = b.nav.copy()
    for i, d in enumerate(b.days):
        for ex, pay, amt in b.div:
            if ex == d:
                queue[pay] = queue.get(pay, 0) + q * amt
                earned += q * amt
        payment = queue.pop(d, 0)
        delta += payment
        earned -= payment
        p = b.price[i]
        available = b.cash[i] + delta
        short = np.maximum(short, -available)
        sell = redeem(q, p, -available) if unwind else np.zeros_like(q)
        proceeds, fee, tax = sale(sell, p)
        delta += proceeds
        taxes += tax
        q -= sell
        peak = np.maximum(peak, -(b.cash[i] + delta))
        target = budget[i - 1] if i else np.zeros_like(q)
        increase = target - q * (b.close[i - 1] if i else 0)
        cap = np.where(
            (peak == 0) & (available > 0), np.minimum(available, increase), 0
        )
        buy = shares(np.maximum(0, cap), p)
        debit = cost(buy, p)
        spent += debit
        delta -= debit
        q += buy
        dayfee = fee + debit - buy * p
        fees += dayfee
        buys += buy > 0
        sells += sell > 0
        turnover += (buy + sell) * p
        nav[i] += delta + earned + q * b.close[i]
        assert np.all(q >= 0) and not np.any((sell > 0) & (buy > 0))
        series.append(
            pd.DataFrame(
                {
                    "strategy": label,
                    "date": d,
                    "account": b.ids,
                    "target": target / UNIT,
                    "buy": buy,
                    "sell": sell,
                    "shares": q,
                    "price": p / UNIT,
                    "fee": dayfee / UNIT,
                    "tax": tax / UNIT,
                    "cash": (b.cash[i] + delta) / UNIT,
                    "dividend_paid": np.broadcast_to(payment, q.shape) / UNIT,
                    "receivable": earned / UNIT,
                    "original_nav": b.nav[i] / UNIT,
                    "nav": nav[i] / UNIT,
                }
            )
        )
    exit_net, exit_fee, exit_tax = sale(q, b.close[-1])
    gain = nav[-1] - b.nav[-1]
    assert np.array_equal(delta + earned + exit_net, gain - exit_fee - exit_tax)

    def dd(v):
        return (v / np.maximum.accumulate(v, axis=0) - 1).min(axis=0) * 100

    detail = pd.DataFrame(
        {
            "strategy": label,
            "account": b.ids,
            "initial": b.initial / UNIT,
            "original_gain": (b.nav[-1] - b.initial) / UNIT,
            "customer_gain": (nav[-1] - b.initial) / UNIT,
            "extra_gain": gain / UNIT,
            "extra_after_exit": (gain - exit_fee - exit_tax) / UNIT,
            "original_pct": (b.nav[-1] / b.initial - 1) * 100,
            "return_pct": (nav[-1] / b.initial - 1) * 100,
            "original_mdd": dd(b.nav),
            "mdd": dd(nav),
            "buys": buys,
            "sells": sells,
            "purchase_cost": spent / UNIT,
            "turnover": turnover / UNIT,
            "fees": fees / UNIT,
            "tax": taxes / UNIT,
            "exit_fee": exit_fee / UNIT,
            "exit_tax": exit_tax / UNIT,
            "pre_sale_gap": short / UNIT,
            "gap": peak / UNIT,
        }
    )
    return detail, pd.concat(series, ignore_index=True)


def summarize(a):
    sums = [
        "initial",
        "original_gain",
        "customer_gain",
        "extra_gain",
        "extra_after_exit",
        "buys",
        "sells",
        "purchase_cost",
        "turnover",
        "fees",
        "tax",
        "exit_fee",
        "exit_tax",
        "pre_sale_gap",
        "gap",
    ]
    means = ["original_pct", "return_pct", "original_mdd", "mdd"]
    return dict(
        **a[sums].sum().to_dict(),
        **a[means].mean().to_dict(),
        winners=(a.extra_gain > 0).sum(),
        losers=(a.extra_gain < 0).sum(),
        median_gain=a.extra_gain.median(),
        need_sale=(a.pre_sale_gap > 0).sum(),
        unfunded=(a.gap > 0).sum(),
    )


def main():
    b = Book()
    OUT.mkdir(exist_ok=True, parents=True)
    tails = [0, 0.05, 0.1]
    budgets, _alphas, lam, f, r = signals(b.cash, tails)
    records = []
    for k, tail in enumerate(tails):
        for unwind in [True, False]:
            label = f"q{round(tail * 100)}" + ("_redeem" if unwind else "_hold")
            a, d = replay(b, budgets[k], label, unwind)
            records.append(a)
    for tail in [0.01, 0.025, 0.05, 0.1]:
        for name, values in [("ewma", f), ("current", b.cash)]:
            budget, alpha = lower_rank(b.cash, values, r, tail)
            label = f"{name}_rank{100 * tail:g}"
            a, d = replay(b, budget, label)
            records.append(a)
            if label == "ewma_rank5":
                for key, v in {
                    "weight": lam,
                    "forecast": f / UNIT,
                    "reserve": r / UNIT,
                    "alpha": alpha,
                    "next_target": budget / UNIT,
                }.items():
                    d[key] = v.ravel()
                d.to_csv(OUT / "ewma_daily.csv", index=False)
                records.append(replay(b, budget, "ewma_rank5_hold", False)[0])
    detail = pd.concat(records)
    detail.to_csv(OUT / "ewma_accounts.csv", index=False)
    summary = pd.DataFrame(
        [dict(strategy=s, **summarize(a)) for s, a in detail.groupby("strategy")]
    )
    summary["original_commissions"] = b.original_fees.sum() / UNIT
    summary["total_commissions"] = summary.original_commissions + summary.fees
    summary["mean_extra_gain"] = summary.extra_gain / len(b.ids)
    summary["extra_commissions_after_exit"] = summary.fees + summary.exit_fee
    summary.to_csv(OUT / "ewma_summary.csv", index=False)
    print(summary.to_string(index=False))


if __name__ == "__main__":
    main()
