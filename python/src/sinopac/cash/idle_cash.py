"""Run with python -m sinopac.cash.idle_cash. Amounts in 1/10000 TWD internally.
One signal after close, cash-capped VWAP execution after original next-day fills.
Keep the original book intact to measure funding needs. Negative incremental
cash is bridged at zero interest, with the liability deducted from NAV.
"""

from sinopac.paths import REPO_ROOT
from pathlib import Path
import numpy as np
import pandas as pd

ROOT = REPO_ROOT
OUT = ROOT / "results/idle_cash"
UNIT = 10000


def cost(q, price):
    gross = q * price
    fee = np.maximum(
        (gross * 1425 + 5_000_000_000) // 10_000_000_000, np.where(q >= 1000, 20, q > 0)
    )
    return gross + fee * UNIT


def shares(budget, price):
    lo = np.zeros_like(budget, dtype=np.int64)
    hi = budget // price + 1
    while np.any(hi - lo > 1):
        mid = (hi + lo) // 2
        ok = cost(mid, price) <= budget
        lo, hi = np.where(ok, mid, lo), np.where(ok, hi, mid)
    return lo


class Book:
    def __init__(self):
        parts = []
        for model in ["sol", "terra"]:
            base = ROOT / "data/run_records" / f"cli_{model}_high"
            a = pd.read_parquet(str(base) + "_daily_accounts.parquet")
            a = a[a["group"] == "retail"].copy()
            t = pd.read_csv(base / "trades.csv").sort_values("trade_id")
            t = t[t.account_id.isin(a.agent_id)]
            # Buys follow sells, so closing cash captures every new deficit.
            assert not (
                t.side.eq("BUY")
                .astype(int)
                .groupby([t.account_id, t.settlement_date])
                .diff()
                < 0
            ).any()
            assert (t.side == "BUY").sum() == a.n_buys.sum()
            a["id"] = model + "/" + a.agent_id
            parts.append(a)
        df = pd.concat(parts).sort_values(["date", "id"])
        self.ids = df.id.unique()
        self.days = pd.DatetimeIndex(df.date.unique())

        def matrix(col):
            m = df.pivot(index="date", columns="id", values=col)
            assert m.shape == (len(self.days), len(self.ids)) and not m.isna().any().any()
            return np.rint(m.to_numpy() * UNIT).astype("int64")

        self.original_fees = matrix("commission_twd").sum(axis=0)
        self.buy_days = matrix("n_buys") > 0
        self.sell_days = matrix("n_sells") > 0
        self.cash = matrix("cash_twd")
        self.nav = matrix("account_value_twd")
        self.initial = matrix("initial_capital_twd")[0]
        assert self.cash.min() >= 0 and np.all(
            (np.diff(self.cash, axis=0) >= 0) | (matrix("n_buys")[1:] > 0)
        )
        tej = ROOT / "data/metadata/tej"
        px = pd.read_parquet(tej / "etf_0050_daily.parquet")
        px.index = pd.to_datetime(px.date)
        prices = px.loc[self.days, ["vwap", "close"]].astype(float).to_numpy()
        assert np.all(prices > 0)
        self.price, self.close = np.rint(prices.T * UNIT).astype("int64")
        self.div = [
            (
                pd.Timestamp(r.ex_date),
                pd.Timestamp(r.payment_date),
                round(float(r.cash_per_share) * UNIT),
            )
            for r in pd.read_parquet(
                tej / "etf_0050_cash_dividends.parquet"
            ).itertuples()
        ]


class Trial:
    def __init__(self, b, w, start, end):
        self.b, self.w, self.start, self.end = b, w, start, end
        assert w <= start < end <= len(b.days)
        self.low = b.cash[start - w : start].min(axis=0)
        self.current = b.cash[start - 1]
        self.p = b.price[start]
        self.cap = b.cash[start]
        days = b.days[start:end]
        self.paid = np.zeros((len(days), 1), dtype="int64")
        self.earned = self.paid.copy()
        for ex, pay, amt in b.div:
            if ex > days[0]:
                self.paid[days >= pay] += amt
                self.earned[days >= ex] += amt

    def quantity(self, x, y):
        # x = investment fraction, y = x * (1 - reserve fraction)
        budget = np.floor(np.minimum(x * self.low, y * self.current)).astype("int64")
        return shares(np.minimum(budget, self.cap), self.p)

    def gap(self, q):
        return np.maximum(
            0,
            cost(q, self.p)
            - (self.b.cash[self.start : self.end] + self.paid * q).min(axis=0),
        )

    def boundaries(self):
        # Find the first whole share that breaks an original buy. Only used in training.
        lo = np.zeros_like(self.low)
        hi = self.quantity(1.0, 1.0) + 1
        while np.any(hi - lo > 1):
            mid = (lo + hi) // 2
            bad = self.gap(mid) > 0
            hi, lo = np.where(bad, mid, hi), np.where(bad, lo, mid)
        hurdle = cost(hi, self.p)
        return hurdle, self.low, self.current

    def run(self, x, y, name, scope, begin=0):
        b, s, e = self.b, self.start, self.end
        q = self.quantity(x, y)
        debit = cost(q, self.p)
        nav = b.nav[begin:e].copy()
        nav[s - begin :] += (b.close[s:e, None] + self.earned) * q - debit
        gap = self.gap(q)
        ret = nav[-1] / nav[0] - 1
        dd = (nav / np.maximum.accumulate(nav, axis=0) - 1).min(axis=0)
        fee = (debit - self.p * q) // UNIT
        meta = dict(
            scope=scope,
            strategy=name,
            days=self.w,
            execution=b.days[s].date(),
            alpha=x,
            reserve_fraction=1 - y / x if x else 0,
        )
        detail = pd.DataFrame(
            dict(
                **meta,
                account=b.ids,
                current=self.current / UNIT,
                low=self.low / UNIT,
                reserve=self.current * meta["reserve_fraction"] / UNIT,
                shares=q,
                outlay=debit / UNIT,
                return_pct=100 * ret,
                mdd_pct=100 * dd,
                peak_gap=gap / UNIT,
                fee=fee,
            )
        )
        return dict(
            **meta,
            invested=int((q > 0).sum()),
            mean_outlay=debit.mean() / UNIT,
            return_pct=100 * ret.mean(),
            mdd_pct=100 * dd.mean(),
            affected=int((gap > 0).sum()),
            sum_peak_gap=gap.sum() / UNIT,
            fees=fee.sum(),
        ), detail


def search(trials, limits):
    # Each account-origin fails iff x*low >= hurdle AND y*cash >= hurdle.
    # Between adjacent x boundaries the largest feasible y dominates smaller y.
    # Use a half-unit cushion (< NT$0.0001) at strict boundaries.
    hurdle, low, cash = [np.stack(v) for v in zip(*(t.boundaries() for t in trials))]
    candidates = np.unique(np.minimum(1.0, (hurdle - 0.5) / np.maximum(1, low)))
    best = {}
    for x in candidates:
        # Count a household once even if multiple training origins fail.
        thresholds = np.sort(
            np.where(
                x * low >= hurdle, (hurdle - 0.5) / np.maximum(1, cash), np.inf
            ).min(axis=0)
        )
        for k in limits:
            y = min(x, thresholds[k] if k < len(thresholds) else np.inf)
            amounts = [cost(t.quantity(x, y), t.p) for t in trials]
            score = np.mean(amounts / trials[0].b.initial)
            if k not in best or score > best[k][0]:
                best[k] = score, x, y
    return best


def repeat(b, w, x, y, name, start, begin):
    """Every 20 sessions, top up to a cumulative cost target, never sell.
    Use the original book (cash before overlay) to avoid reusing the same budget.
    Stop reminders after any funding shortfall for that account.
    """
    q = np.zeros(len(b.ids), dtype="int64")
    debit, fee, peak, paid, earned = [q.copy() for _ in range(5)]
    queue = {}
    nav = b.nav[begin:].copy()
    for i in range(start, len(b.days)):
        date = b.days[i]
        for ex, pay, amt in b.div:
            if ex == date:
                earned += q * amt
                queue[pay] = queue.get(pay, 0) + q * amt
        paid += queue.pop(date, 0)
        cash = b.cash[i] + paid - debit
        peak = np.maximum(peak, -cash)
        if (i - start) % 20 == 0:
            target = np.minimum(x * b.cash[i - w : i].min(axis=0), y * b.cash[i - 1])
            budget = np.maximum(0, np.minimum(target.astype("int64") - debit, cash))
            add = shares(np.where(peak > 0, 0, budget), b.price[i])
            spent = cost(add, b.price[i])
            fee += (spent - add * b.price[i]) // UNIT
            debit += spent
            q += add
        nav[i - begin] += b.close[i] * q + earned - debit
    return dict(
        strategy=name,
        days=w,
        alpha=x,
        reserve_fraction=1 - y / x if x else 0,
        execution=b.days[start].date(),
        invested=int((q > 0).sum()),
        mean_outlay=debit.mean() / UNIT,
        return_pct=100 * (nav[-1] / nav[0] - 1).mean(),
        mdd_pct=100 * (nav / np.maximum.accumulate(nav, axis=0) - 1).min(axis=0).mean(),
        affected=int((peak > 0).sum()),
        sum_peak_gap=peak.sum() / UNIT,
        fees=fee.sum(),
    )


def main():
    recurring, rolling = [], []
    OUT.mkdir(exist_ok=True, parents=True)
    b = Book()
    # C uses current cash only. Match the A start for full-period comparisons.
    rows, details, curve, fits = [], [], [], []

    def save(*args):
        row, d = args
        rows.append(row)
        details.append(d)

    for w, label in [(20, "A"), (60, "B"), (1, "C")]:
        first = max(20, w)
        trial = Trial(b, w, first, len(b.days))
        for i, x in enumerate([0.0, 0.25, 0.5, 1.0]):
            recurring.append(repeat(b, w, x, x, label + str(i), first, 0))
            save(*trial.run(x, x, label + str(i), "full"))
        for x in np.linspace(0, 1, 201):
            curve.append(trial.run(x, x, "no_reserve", "full")[0])
        train = [Trial(b, w, s, 121) for s in range(60, 120, 20)]
        test = Trial(b, w, 121, len(b.days))
        for i, x in enumerate([0.0, 0.25, 0.5, 1.0]):
            save(*test.run(x, x, label + str(i), "test", 120))
        for k, (score, x, y) in search(train, range(41)).items():
            failed = np.any([t.gap(t.quantity(x, y)) > 0 for t in train], axis=0).sum()
            assert failed <= k
            fits.append(
                dict(
                    days=w,
                    limit=k,
                    train_affected=failed,
                    train_outlay_pct=100 * score,
                    **{
                        key: value
                        for key, value in test.run(x, y, f"limit_{k}", "test", 120)[
                            0
                        ].items()
                        if key != "days"
                    },
                )
            )
            if k in (0, 1, 2, 4, 10):
                for start in range(121, 183, 20):
                    rolling.append(
                        Trial(b, w, start, start + 60).run(
                            x, y, f"limit_{k}", "rolling", start - 1
                        )[0]
                    )
                recurring.append(repeat(b, w, x, y, f"limit_{k}", 121, 120))
                save(*test.run(x, y, f"limit_{k}", "test", 120))
    for name, data in [
        ("rolling", pd.DataFrame(rolling)),
        ("recurring", pd.DataFrame(recurring)),
        ("summary", pd.DataFrame(rows)),
        ("accounts", pd.concat(details)),
        ("curve", pd.DataFrame(curve)),
        ("search", pd.DataFrame(fits)),
    ]:
        data.to_csv(OUT / f"{name}.csv", index=False)
    print(pd.DataFrame(rows).round(5).to_string(index=False))


if __name__ == "__main__":
    main()
