"""python -m sinopac.cash.threshold_cash in the ML environment with C++17 compiler.
Fixed trigger sweeps use hindsight. Online predictions and historical policy
selection only see the prefix ending on the signal date. All purchases use
the following VWAP after original trades. No repeated summing of trial profits.
"""

import ctypes as ct
import subprocess
import tempfile
from pathlib import Path

import numpy as np
import pandas as pd
from sinopac.cash.ewma_cash import replay, summarize
from sinopac.cash.idle_cash import OUT, UNIT, Book
from scipy.stats import qmc

DEST = OUT / "threshold"
COLS = [
    "extra_gain",
    "extra_after_exit",
    "fees",
    "need_sale",
    "sum_pre_sale_peaks",
    "unfunded",
    "winners",
    "losers",
    "mdd",
    "return_pct",
    "purchase_cost",
]


class Engine:
    def __init__(self, b):
        self.b = b
        with tempfile.TemporaryDirectory() as tmp:
            lib = Path(tmp) / "replay.so"
            subprocess.run(
                [
                    "c++",
                    "-std=c++17",
                    "-O3",
                    "-fPIC",
                    "-shared",
                    str(Path(__file__).parent / "native" / "threshold_engine.cpp"),
                    "-o",
                    str(lib),
                ],
                check=True,
            )
            self.fn = ct.CDLL(str(lib)).simulate
        self.fn.argtypes = [ct.c_int] * 3 + [ct.c_void_p] * 10
        self.fn.restype = None
        ex = np.zeros(len(b.days), dtype=np.int64)
        pay = ex.copy()
        for start, end, amt in b.div:
            if start in b.days:
                ex[b.days.get_loc(start)] = amt
                if end in b.days:
                    pay[b.days.get_loc(end)] = 1
        assert np.all(np.cumsum((ex > 0) - (pay > 0).astype(int)) <= 1)
        self.arrays = [
            np.ascontiguousarray(a, dtype=np.int64)
            for a in (b.cash, b.nav, b.price, b.close, ex, pay)
        ]

    def run(self, pairs, rule=None, trace=False):
        p = np.ascontiguousarray(pairs, dtype=np.float64)
        assert p.ndim == 2 and p.shape[1] == 2 and np.all((p >= 0) & (p <= 1))
        n, m = self.b.cash.shape
        if rule is not None:
            rule = np.ascontiguousarray(rule, dtype=np.float64)
            assert rule.shape == (n, m) and np.all((rule >= 0) & (rule <= 1))
        out = np.empty((len(p), len(COLS)))
        path = np.zeros((len(p), n, 3)) if trace else None
        ptrs = [
            None if a is None else a.ctypes.data
            for a in self.arrays + [rule, p, out, path]
        ]
        self.fn(n, m, len(p), *ptrs)
        return pd.DataFrame(
            np.column_stack((p, out)), columns=["theta", "alpha"] + COLS
        ), path


def sweep(engine):
    # Include ratio endpoints and extra points near the strict liquidity boundary.
    theta = np.unique(np.r_[np.linspace(0, 1, 1001), 1 - np.geomspace(1e-6, 0.1, 251)])
    curve, _ = engine.run(np.column_stack((theta, np.ones_like(theta))))
    curve.to_csv(DEST / "curve.csv", index=False)
    points = qmc.Sobol(d=2, seed=708).random_base2(13)
    points = np.vstack((points, np.c_[points[:, 0], 10 ** (-6 * points[:, 1])]))
    joint, _ = engine.run(points)
    # Refine promising regions without assuming a monotone profit response.
    combined = pd.concat([curve, joint], ignore_index=True)
    picks = []
    for label, df in [("single", curve), ("joint", combined)]:
        for limit in [0, 1, 2, 4, 10, 40]:

            def top(frame, limit=limit):
                return (
                    frame[(frame.need_sale <= limit) & (frame.unfunded == 0)]
                    .nlargest(1, "extra_after_exit")
                    .iloc[0]
                )

            best = top(df)
            for scale in [0.002, 0.0001, 0.000005, 0.00000025]:
                grid = np.linspace(-1, 1, 11) * scale
                offsets = (
                    np.array(np.meshgrid(grid, grid if label == "joint" else [0]))
                    .reshape(2, -1)
                    .T
                )
                candidates = offsets + best[["theta", "alpha"]].values
                tmp, _ = engine.run(np.clip(candidates, 0, 1))
                best = top(tmp)
            picks.append(dict(kind=label, limit=limit, **best.to_dict()))
    pd.DataFrame(picks).to_csv(DEST / "hindsight.csv", index=False)
    joint.to_parquet(DEST / "joint.parquet", index=False)
    return pd.DataFrame(picks)


def online(path, params, limit):
    # At each close choose the highest after-sale P&L among feasible past
    # simulations. No trade wins ties. This is not a guarantee for the next day.
    gain, need, miss = path.transpose(2, 0, 1)
    best = np.argmax(np.where((need <= limit) & (miss == 0), gain, -np.inf), axis=0)
    return params[best]


def targets(b, theta, alpha):
    return (np.maximum(0, b.cash - theta * b.nav) * alpha).astype(np.int64)


def learn(b):
    from catboost import CatBoostRegressor
    from lightgbm import LGBMRegressor
    from sinopac.cash.ml_cash import features

    X = features(b)
    # Use the pre-decision state at each historical origin. Label: reserve as
    # a fraction of assets that would have covered all later net cash declines
    # seen by the training close. Never read a future minimum at prediction time.
    rules = {
        key: np.ones_like(b.cash, dtype=float)
        for key in [
            "pooled",
            "personal",
            "lightgbm",
            "catboost",
            "lightgbm_no_bias",
            "cross",
        ]
    }
    ids = np.arange(len(b.ids))
    for s in range(1, len(b.days)):
        lows = np.minimum.accumulate(b.cash[s:0:-1], axis=0)[::-1]
        y = np.maximum(0, b.cash[:s] - lows) / b.nav[:s]
        rules["pooled"][s] = np.quantile(y, 0.95)
        rules["personal"][s] = np.quantile(y, 0.95, axis=0)
        for name in ("lightgbm", "catboost", "lightgbm_no_bias", "cross"):
            data = X if name != "lightgbm_no_bias" else X[:, :, :-3]
            for held in (
                [ids < 20, ids >= 20] if name == "cross" else [np.ones(len(ids), bool)]
            ):
                use = ~held if name == "cross" else held
                a = data[:s, use].reshape(-1, data.shape[-1])
                target = y[:, use].ravel()
                test = data[s, held]
                if not np.ptp(target) or not np.ptp(a, axis=0).any():
                    p = np.quantile(target, 0.95)
                elif name == "catboost":
                    model = CatBoostRegressor(
                        loss_function="Quantile:alpha=0.95",
                        iterations=45,
                        learning_rate=0.1,
                        depth=4,
                        random_seed=708,
                        verbose=False,
                        allow_writing_files=False,
                        thread_count=1,
                    )
                    p = model.fit(a, target).predict(test, thread_count=1)
                else:
                    model = LGBMRegressor(
                        objective="quantile",
                        alpha=0.95,
                        n_estimators=45,
                        num_leaves=8,
                        min_child_samples=20,
                        learning_rate=0.1,
                        random_state=708,
                        verbosity=-1,
                        n_jobs=1,
                        force_col_wise=True,
                    )
                    p = model.fit(a, target).booster_.predict(test, num_threads=1)
                rules[name][s, held] = np.clip(p, 0, 1)
    return rules


def fractions(cash, capacity, tail, interpolate=False):
    # Continuous breakpoints: realized minimum balance / proposed excess.
    # Count only prior positive excesses; one zero sentinel for unseen downside.
    out = np.zeros_like(cash, dtype=float)
    for s in range(1, len(out)):
        low = np.minimum.accumulate(cash[s:0:-1], axis=0)[::-1]
        ok = np.where(
            capacity[:s] > 0, np.minimum(1, low / np.maximum(1, capacity[:s])), np.inf
        )
        count = (capacity[:s] > 0).sum(axis=0)
        pos = tail * (count if interpolate else count + 1)
        k = np.floor(pos).astype(int)
        ix = np.arange(len(count))
        vals = np.sort(np.vstack([np.zeros(len(count)), ok]), axis=0)
        out[s] = vals[k, ix]
        if interpolate:
            out[s] += (pos - k) * (vals[np.ceil(pos).astype(int), ix] - out[s])
    return out


def compare(b, engine, rules, picks):
    details = []
    books = []

    def add(label, th, al, unwind=True, budget=None, save=False):
        if budget is None:
            budget = targets(b, th, al)
        d, log = replay(b, budget, label, unwind)
        log["net_outlay"] = log.eval("(buy-sell)*price+fee+tax-dividend_paid")
        displacement = log.groupby("account").net_outlay.cumsum().clip(lower=0)
        weights = np.r_[np.diff(b.days.values.astype("datetime64[D]")).astype(int), 0]
        d["deposit_years"] = (
            displacement.values.reshape(b.cash.shape) * weights[:, None]
        ).sum(0) / 365
        d["first_fee"] = (
            log[log.buy > 0]
            .groupby("account")
            .fee.first()
            .reindex(b.ids, fill_value=0)
            .values
        )
        d["first_buy"] = (
            log[log.buy > 0].groupby("account").date.min().reindex(b.ids).values
        )
        details.append(d)
        if save:
            log["theta"] = np.broadcast_to(th, b.cash.shape).ravel()
            log["alpha"] = np.broadcast_to(al, b.cash.shape).ravel()
            log["signal_budget"] = budget.ravel() / UNIT
            log["baseline_cash"] = b.cash.ravel() / UNIT
            log["baseline_assets"] = b.nav.ravel() / UNIT
            books.append(log)
        return d

    add("original", 1.0, 0.0)
    # Exact floor of original cash, committed once. Fills only at first VWAP.
    oracle = np.zeros_like(b.cash)
    oracle[0] = b.cash.min(axis=0)
    d = add("oracle_once", 0, 0, budget=oracle)
    assert not d.pre_sale_gap.any()
    d.assign(
        floor=oracle[0] / UNIT,
        mean_cash=b.cash.mean(axis=0) / UNIT,
        floor_pct=100 * oracle[0] / b.initial,
    ).to_csv(DEST / "oracle.csv", index=False)
    for row in picks.itertuples():
        a = add(f"lookback_{row.kind}_{row.limit}", row.theta, row.alpha)
        for key in ("extra_gain", "fees", "extra_after_exit", "purchase_cost"):
            assert abs(a[key].sum() - getattr(row, key)) < 1e-4
    # Rolling policy learned from the past replay of a fixed, data-independent
    # candidate set. Include all-cash as the tie winner.
    pairs = np.vstack(
        (
            [1, 0],
            np.c_[np.linspace(1, 0, 1001), np.ones(1001)],
            qmc.Sobol(2, seed=708).random_base2(11),
        )
    )
    _, path = engine.run(pairs, trace=True)
    for limit in [0, 2, 4]:
        for name, n in [("common", 1002), ("joint", len(pairs))]:
            sel = online(path[:n], pairs[:n], limit)
            add(f"online_{name}_{limit}", sel[:, 0, None], sel[:, 1, None], save=True)
    for name, theta in rules.items():
        cap = targets(b, theta, 1.0)
        add(name + "_full", theta, 1.0, save=True)
        for tail in [0.01, 0.025, 0.05, 0.1]:
            label = f"{name}_{100 * tail:g}"
            alpha = fractions(b.cash, cap, tail)
            add(label, theta, alpha, save=True)
            add(label + "_hold", theta, alpha, False)
            if tail == 0.05:
                add(
                    label + "_smooth",
                    theta,
                    fractions(b.cash, cap, tail, True),
                    save=True,
                )
    acc = pd.concat(details, ignore_index=True)
    acc.to_csv(DEST / "accounts.csv", index=False)
    logs = pd.concat(books, ignore_index=True)
    logs.to_parquet(DEST / "signals.parquet", index=False)
    rows = []
    idx = np.random.default_rng(708).integers(0, 20, (10000, 20))

    def interval(v):
        samples = v.reshape(2, 20).sum(0)[idx].sum(1)
        return np.quantile(samples, [0.025, 0.975])

    for name, a in acc.groupby("strategy", sort=False):
        assert (a.account.values == b.ids).all()
        lo, hi = interval(a.extra_gain.to_numpy())
        ref = acc[acc.strategy == "personal_" + name.split("_")[-1]]
        delta = np.full(3, np.nan)
        if len(ref):
            diff = a.extra_gain.to_numpy() - ref.extra_gain.to_numpy()
            delta = [diff.sum(), *interval(diff)]
        rows.append(
            dict(
                strategy=name,
                **summarize(a),
                participants=(a.buys > 0).sum(),
                mean_gain=a.extra_gain.mean(),
                gain_lo=lo,
                gain_hi=hi,
                delta_simple=delta[0],
                delta_lo=delta[1],
                delta_hi=delta[2],
                original_fees=b.original_fees.sum() / UNIT,
                fees_after_exit=(a.fees + a.exit_fee).sum(),
                deposit_years=a.deposit_years.sum(),
                first_fee=a.first_fee.sum(),
            )
        )
    summary = pd.DataFrame(rows)
    summary.to_csv(DEST / "summary.csv", index=False)
    return summary, acc, logs


def offer(summary):
    # p and p0 are hypothetical shares of eligible accounts taking the full
    # strategy. Random participation assumed, no causal response estimated.
    rows = []
    for s in summary.itertuples():
        if (
            s.unfunded
            or not s.participants
            or s.strategy.endswith("_hold")
            or s.strategy.startswith(("oracle", "lookback"))
        ):
            continue
        for share in [0, 0.5, 1]:
            for spread in [0, 0.001, 0.005, 0.01]:
                gross = share * s.fees - spread * s.deposit_years
                for offer, cost in [
                    ("none", 0),
                    ("first_fee", s.first_fee),
                    ("50_TWD", 50 * s.participants),
                    ("100_TWD", 100 * s.participants),
                    ("200_TWD", 200 * s.participants),
                    ("half_fees", s.fees * 0.5),
                ]:
                    p0 = 0.25
                    for uptake in [0.25, 0.50, 0.75, 1.0]:
                        rows.append(
                            {
                                "strategy": s.strategy,
                                "share": share,
                                "spread": spread,
                                "offer": offer,
                                "baseline": p0,
                                "uptake": uptake,
                                "subsidy": cost * uptake,
                                "customer_change": (s.extra_gain + cost) * uptake,
                                "institution_change": (gross - cost) * uptake,
                                "vs_no_reward": (gross - cost) * uptake - p0 * gross,
                                "break_even_uptake": p0 * gross / (gross - cost)
                                if gross > cost
                                else np.nan,
                                "max_reward_per_participant": gross
                                * (uptake - p0)
                                / (uptake * s.participants),
                            }
                        )
    pd.DataFrame(rows).to_csv(DEST / "incentives.csv", index=False)


def dashboard(stats):
    import json

    table = stats.set_index("strategy")
    logs = pd.read_parquet(DEST / "signals.parquet")
    logs = logs[logs.date < logs.date.max()]
    bands = logs.groupby("strategy").theta.quantile([0.25, 0.5, 0.75]).unstack()
    alpha = logs[logs.signal_budget > 0].groupby("strategy").alpha.median()
    data = {}
    for model, label in [
        ("catboost", "CatBoost"),
        ("lightgbm", "LightGBM"),
        ("personal", "個人歷史分位數"),
        ("pooled", "共同歷史分位數"),
    ]:
        for q in ("2.5", "5", "1", "10"):
            key = f"{model}_{q}"
            row = table.loc[key].to_dict()
            row["hold"] = table.loc[key + "_hold", "gap"]
            row["lower"], row["median"], row["upper"] = bands.loc[key].values
            row["portion"] = alpha.get(key, 0)
            row["min_obs"] = int(100 / float(q)) - 1
            data[f"{label}　{q}%"] = {
                k: float(v) for k, v in row.items() if np.isfinite(v)
            }
    curve = pd.read_csv(DEST / "curve.csv")
    grid = curve.iloc[
        np.abs(curve.theta.values[:, None] - np.linspace(0, 1, 1001)).argmin(axis=0)
    ]
    points = (
        grid[["need_sale", "extra_gain", "fees", "unfunded"]]
        .round()
        .astype(int)
        .values.tolist()
    )
    template = Path(__file__).parent / "native" / "threshold_view.html".read_text()
    (DEST / "calculator.html").write_text(
        template.replace("__SUMMARY__", json.dumps(data)).replace(
            "__CURVE__", json.dumps(points)
        )
    )


def main(rules=None):
    DEST.mkdir(exist_ok=True, parents=True)
    b = Book()
    engine = Engine(b)
    picks = sweep(engine)
    if rules is None:
        rules = learn(b)
    stats, _acc, _logs = compare(b, engine, rules, picks)
    offer(stats)
    dashboard(stats)
    print(
        stats[
            [
                "strategy",
                "extra_gain",
                "fees",
                "need_sale",
                "unfunded",
                "winners",
                "losers",
            ]
        ]
        .round(1)
        .to_string(index=False)
    )


if __name__ == "__main__":
    main()
