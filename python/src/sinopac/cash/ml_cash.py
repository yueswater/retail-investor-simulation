"""Walk-forward current-status survival regression for the original retail ledgers.
A random inspection (h, a) asks whether a cash draw below a*C occurred by h.
Only completed inspections enter each fit. This estimates 1-S(h|x,a) directly.
No forecast assumes the last date of the experiment is known.
"""

import numpy as np
import pandas as pd
from catboost import CatBoostClassifier
from sinopac.cash.ewma_cash import lower_rank, replay, summarize
from sinopac.cash.idle_cash import OUT, ROOT, UNIT, Book
from lightgbm import LGBMClassifier
from scipy.optimize import minimize
from scipy.special import expit
from sklearn.ensemble import RandomForestClassifier

DEST = OUT / "ml"
SEED = 708
LEVELS = np.array([0.01, 0.025, 0.05, 0.10])


def features(b):
    blocks = []
    for model in ("sol", "terra"):
        root = ROOT / "data/run_records"
        key = f"cli_{model}_high"
        a = pd.read_parquet(root / f"{key}_daily_accounts.parquet")
        a = a[a.group == "retail"].copy()
        a.date = pd.to_datetime(a.date)
        a = a.set_index(["date", "agent_id"]).sort_index()
        pos = pd.read_parquet(root / f"{key}_daily_positions.parquet")
        pos = pos[pos.agent_id.str.startswith("retail")].copy()
        pos.date = pd.to_datetime(pos.date)
        pos.ticker = pos.ticker.astype(str)
        pos["pnl"] = pos.close_twd - pos.average_cost_twd
        pos["gain"] = pos.pnl > 0
        pos["loss"] = pos.pnl < 0
        pos["sq"] = pos.market_value_twd**2
        pos["unreal"] = pos.pnl * pos.shares
        orders = pd.read_csv(root / key / "orders.csv", dtype={"ticker": str})
        sell = orders.loc[
            orders.side == "SELL", ["trade_date", "account_id", "ticker"]
        ].drop_duplicates()
        sell.columns = ["date", "agent_id", "ticker"]
        sell.date = pd.to_datetime(sell.date.astype(str))
        # Decisions on day d are lagged so they cannot reveal pending orders.
        pos = pos.merge(
            sell.assign(sold=1), how="left", on=["date", "agent_id", "ticker"]
        )
        for v in ("gain", "loss"):
            pos["sell_" + v] = pos[v] * pos.sold.fillna(0)
        sums = pos.groupby(["date", "agent_id"])[
            ["gain", "loss", "sell_gain", "sell_loss", "sq", "unreal"]
        ].sum()
        a = a.join(sums).fillna(0)
        choices = pd.read_parquet(
            ROOT / "results/lottery_max" / key / "buy_choices_full.parquet"
        )
        choices["date"] = pd.to_datetime(choices.trade_date.astype(str))
        ranks = choices.groupby(["date", "agent_id"]).max1_excess_rank.agg(
            ["sum", "count"]
        )
        a = a.join(ranks).fillna(0)
        for agent, z in a.groupby(level=1):
            z = z.droplevel(1).reindex(b.days)
            c = z.cash_twd
            cap = z.initial_capital_twd
            buys = z.buy_amount_twd
            t = np.arange(1, len(z) + 1)
            x = pd.DataFrame(index=b.days)
            x["cash"] = c / cap
            x["share"] = c / z.account_value_twd
            x["max_drop"] = (c.cummax() - c).cummax() / cap
            x["min"] = c.cummin() / cap
            x["vol"] = c.expanding().std().fillna(0) / cap
            x["change"] = c.diff().fillna(0) / cap
            x["buy_freq"] = z.n_buys.cumsum() / t
            x["gap"] = t - np.maximum.accumulate(np.where(buys > 0, t, 0))
            x["avg_buy"] = buys.cumsum() / z.n_buys.cumsum().clip(lower=1) / cap
            x["max_buy"] = buys.cummax() / cap
            x["positions"] = z.n_positions
            x["hhi"] = z.sq / z.holdings_value_twd.clip(lower=1) ** 2
            x["unreal"] = z.unreal / cap
            x["turnover"] = (buys + z.sell_amount_twd).cumsum() / cap / t

            def lag_ratio(num, den, z=z):
                return (z[num].cumsum() / z[den].cumsum().clip(lower=1)).shift(
                    fill_value=0
                )

            x["disposition"] = lag_ratio("sell_gain", "gain") - lag_ratio(
                "sell_loss", "loss"
            )
            x["max_rank"] = lag_ratio("sum", "count")
            blocks.append((model + "/" + agent, x))
    blocks.sort(key=lambda a: a[0])
    assert list(b.ids) == [a for a, _ in blocks]
    X = np.stack([z.values for _, z in blocks], axis=1)
    assert np.isfinite(X).all()
    return X


def inspect(cash, seed, draws=5):
    # Each origin samples horizons uniformly across its available history.
    # h=1 also included to observe early outcomes. Truncate at last known data
    # for scoring only; fitting separately filters by observation date.
    rng = np.random.default_rng(seed)
    t, j, k = np.indices((*cash.shape, draws)).reshape(3, -1)
    h = 1 + (rng.random(len(t)) * t).astype(int)
    h[k == 0] = 1
    alpha = np.random.default_rng(seed + 2000).random(len(t))
    ok = t + h < len(cash)
    t, j, h, alpha = [v[ok] for v in (t, j, h, alpha)]
    ratio = np.empty(len(t))
    for s in np.unique(t):
        u = np.flatnonzero(t == s)
        lows = np.minimum.accumulate(cash[s + 1 :], axis=0)
        ratio[u] = lows[h[u] - 1, j[u]] / np.maximum(1, cash[s, j[u]])
    return t, j, h, alpha, np.minimum(1, ratio)


def fit_model(name, X, y):
    limits = [0] * (X.shape[1] - 2) + [1, 1]
    if name in ["logit", "quantile"]:
        mean = X.mean(axis=0)
        std = X.std(axis=0).clip(min=1e-6)

        def transform(a):
            return np.column_stack((np.ones(len(a)), (a - mean) / std))

        z = transform(X)

        def obj(w):
            u = z @ w
            if name == "logit":
                loss = np.logaddexp(0, u) - y * u
                g = expit(u) - y
            else:
                # Smoothed 5% pinball regression for minimum retained fraction.
                r = u - y
                loss = 0.005 * np.logaddexp(0, r / 0.005) - 0.05 * r
                g = expit(r / 0.005) - 0.05
            reg = np.r_[0, w[1:]] * 0.25
            return loss.sum() + reg @ w / 2, z.T @ g + reg

        bounds = [(None, None)] * z.shape[1]
        if name == "logit":
            bounds[-2:] = [(0, None)] * 2
        else:
            bounds[-1] = (None, 0)
        fit = minimize(
            obj,
            np.zeros(z.shape[1]),
            bounds=bounds,
            jac=True,
            method="L-BFGS-B",
            options={"maxiter": 3000, "ftol": 1e-8},
        )
        if not fit.success:
            raise ValueError(fit.message)

        def predict(a):
            p = transform(a) @ fit.x
            return expit(p) if name == "logit" else p.clip(0, 1)

        return predict
    if name == "forest":
        m = RandomForestClassifier(
            n_estimators=40,
            min_samples_leaf=25,
            max_depth=8,
            monotonic_cst=limits,
            n_jobs=1,
            random_state=SEED,
        )
    elif name == "cat":
        m = CatBoostClassifier(
            iterations=60,
            depth=4,
            learning_rate=0.11,
            monotone_constraints=limits,
            thread_count=1,
            verbose=False,
            allow_writing_files=False,
            random_seed=SEED,
        )
    else:
        m = LGBMClassifier(
            n_estimators=60,
            num_leaves=10,
            learning_rate=0.09,
            min_child_samples=30,
            monotone_constraints=limits,
            verbosity=-1,
            n_jobs=1,
            random_state=SEED,
            force_col_wise=True,
        )
    m.fit(X, y.astype(int))
    if name.startswith("lgb"):
        return lambda a: m.booster_.predict(a, num_threads=1)
    if name == "cat":
        return lambda a: m.predict_proba(a, thread_count=1)[:, 1]
    return lambda a: m.predict_proba(a)[:, 1]


def invert(predict, X, levels):
    # Largest feasible allocation over [0,1]. 16 steps, resolution 1/65536.
    lo = np.zeros((len(levels), len(X)))
    hi = np.ones_like(lo)
    base = np.tile(X, (len(levels), 1))
    for _ in range(16):
        mid = (lo + hi) / 2
        ok = (
            predict(np.column_stack((base, mid.ravel()))).reshape(mid.shape)
            <= levels[:, None]
        )
        lo, hi = np.where(ok, mid, lo), np.where(ok, hi, mid)
    return lo


def walk(name, x, train, test, groups):
    n, m, _ = x.shape
    if name == "lgb_no_bias":
        x = x[:, :, :-3]
    t, j, h, a, r = train
    u, v, d, p, _q = test
    quant = name == "quantile"
    levels = np.array([0.05]) if quant else LEVELS
    estimates = np.full(len(u), np.nan)
    frac = np.zeros((len(levels), n, m))
    # Increasing refit interval; every forecast uses fresh daily account features.
    for k in range(1, int(np.sqrt(n - 1)) + 1):
        start = k * k
        end = min((k + 1) ** 2, n)
        for tr, te in groups:
            mask = (t + h <= start) & tr[j]
            inputs = np.column_stack((x[t[mask], j[mask]], np.log(h[mask])))
            target = r[mask]
            if not quant:
                inputs = np.column_stack((inputs, a[mask]))
                target = a[mask] > target
            if len(np.unique(target)) < 2:
                continue
            model = fit_model(name, inputs, target)
            z = (u >= start) & (u < end) & te[v]
            xx = np.column_stack((x[u[z], v[z]], np.log(d[z])))
            if z.any():
                estimates[z] = model(xx if quant else np.column_stack((xx, p[z])))
            # Risk over a horizon equal to elapsed history. Re-evaluate daily.
            day, person = np.meshgrid(
                np.arange(start, end), np.flatnonzero(te), indexing="ij"
            )
            day, person = day.ravel(), person.ravel()
            xx = np.column_stack((x[day, person], np.log(day)))
            frac[:, day, person] = (
                model(xx)[None, :] if quant else invert(model, xx, levels)
            )
    return levels, frac, estimates


def folds(b, name):
    persona = np.array([int(id.split("-")[-1]) for id in b.ids])
    model = np.array([id.split("/")[0] for id in b.ids])
    if name in ["lgb_persona", "lgb_pair_base"]:
        return [(persona != k, persona == k) for k in np.unique(persona)]
    if name == "lgb_cross":
        return [(model != k, model == k) for k in np.unique(model)]
    everyone = persona > 0
    return [(everyone, everyone)]


def train_all(names):
    b = Book()
    x = features(b)
    train = inspect(b.cash, SEED)
    test = inspect(b.cash, SEED + 1)
    cache = ROOT / ".cache" / "cash"
    cache.mkdir(exist_ok=True, parents=True)
    for name in names:
        print("start", name, flush=True)
        impl = "lgb_no_bias" if name == "lgb_pair_base" else name
        levels, frac, est = walk(impl, x, train, test, folds(b, name))
        np.savez_compressed(cache / f"{name}.npz", levels=levels, frac=frac, est=est)
        print("done", name, np.nanmean(est), flush=True)


NAMES = [
    "lgb",
    "lgb_no_bias",
    "lgb_cross",
    "lgb_persona",
    "lgb_pair_base",
    "logit",
    "cat",
    "forest",
    "quantile",
]


def historical(cash, t, j, h, a):
    # Historical empirical reference. Use same-account completed paths for
    # each inspection horizon, with no access to the next cash movement.
    cdf = np.zeros(len(t))
    cutoff = np.zeros(len(t))
    for horizon in np.unique(h):
        # Path from origin u through u+h is eligible once u+h <= t.
        lows = np.lib.stride_tricks.sliding_window_view(cash[1:], horizon, axis=0).min(
            axis=2
        )
        ratio = np.minimum(1, lows / np.maximum(1, cash[:-horizon]))
        ix = np.flatnonzero((h == horizon) & (t >= horizon))
        count = t[ix] - horizon + 1
        window = np.arange(len(ratio))[:, None] < count
        sample = ratio[:, j[ix]]
        cdf[ix] = ((sample < a[ix]) & window).sum(axis=0) / count
        # Sorted empirical 5th percentile, interpolated within observed paths.
        sample = np.sort(np.where(window, sample, np.inf), axis=0)
        pos = 0.05 * (count - 1)
        k = np.arange(len(ix))
        below = sample[pos.astype(int), k]
        cutoff[ix] = below + (pos % 1) * (sample[np.ceil(pos).astype(int), k] - below)
    return cdf, cutoff


def analyze():
    b = Book()
    DEST.mkdir(exist_ok=True, parents=True)
    cache = ROOT / ".cache" / "cash"
    test = inspect(b.cash, SEED + 1)
    t, j, h, a, r = test
    event = a > r
    pred = {name: np.load(cache / f"{name}.npz") for name in NAMES}
    valid = (t > 0) & np.logical_and.reduce(
        [np.isfinite(f["est"]) for f in pred.values()]
    )
    hist, hq = historical(*[b.cash, t, j, h, a])
    predictions = pd.DataFrame(
        {
            "origin": b.days[t],
            "account": b.ids[j],
            "h": h,
            "alpha": a,
            "realized_retention": r,
            "breach": event,
            "history": hist,
            "hist_q05": hq,
        }
    )
    stats = []
    for name, est in [("history", hist), ("hist_q05", hq)] + [
        (n, f["est"]) for n, f in pred.items()
    ]:
        predictions[name] = est
        for group, select in [
            ("all", valid),
            ("sol", valid & (j < 20)),
            ("terra", valid & (j >= 20)),
            ("long", valid & (h >= t / 2)),
        ]:
            y = event[select]
            p = est[select]
            record = {"model": name, "group": group, "n": len(y)}
            if name in ("hist_q05", "quantile"):
                diff = r[select] - p
                record.update(
                    pinball=np.mean(np.maximum(0.05 * diff, -0.95 * diff)),
                    under_rate=(diff < 0).mean(),
                )
            else:
                record.update(
                    brier=np.mean((p - y) ** 2),
                    mean_prediction=p.mean(),
                    event_rate=y.mean(),
                    low_risk_n=(p <= 0.05).sum(),
                    low_risk_actual=y[p <= 0.05].mean()
                    if (p <= 0.05).any()
                    else np.nan,
                )
            stats.append(record)
    predictions[valid].to_parquet(DEST / "predictions.parquet", index=False)
    pd.DataFrame(stats).to_csv(DEST / "accuracy.csv", index=False)
    print(pd.DataFrame(stats).query("group=='all'").round(5).to_string(index=False))
    reserve = np.maximum.accumulate(
        np.maximum.accumulate(b.cash, axis=0) - b.cash, axis=0
    )
    base, _ = lower_rank(b.cash, b.cash, reserve, 0.05)
    # Match the earlier EWMA availability rule for every primary comparison.
    capacity = np.maximum(0, b.cash - reserve)
    eligible = (np.arange(len(capacity)) + 1) * 0.05 >= 1
    # Event-based alternative. No calendar floor; require a sell after a buy.
    had_buy = np.vstack(
        (
            np.zeros_like(b.buy_days[:1]),
            np.logical_or.accumulate(b.buy_days[:-1], axis=0),
        )
    )
    active = np.logical_or.accumulate(had_buy & b.sell_days, axis=0)
    event_cap = capacity * active
    early = capacity.copy()
    capacity[~eligible] = 0
    details = []
    daily = []

    def run(name, target, unwind=True):
        d, log = replay(b, target, name, unwind)
        d["first_buy"] = (
            log[log.buy > 0].groupby("account").date.min().reindex(b.ids).to_numpy()
        )
        details.append(d)
        if name.endswith("_5") or name == "ewma":
            daily.append(log)

    run("original", np.zeros_like(b.cash))
    run("ewma", base)
    run("minimum", np.minimum.accumulate(b.cash, axis=0) * eligible[:, None])
    historical_fraction = np.zeros_like(b.cash, dtype=float)
    for s in range(1, len(b.cash)):
        low = np.minimum.accumulate(b.cash[s:0:-1], axis=0)[::-1]
        historical_fraction[s] = np.quantile(
            np.minimum(1, low / np.maximum(1, b.cash[:s])), 0.05, axis=0
        )
    run("empirical_event_5", (event_cap * historical_fraction).astype("int64"))
    run(
        "empirical_event_5_hold",
        (event_cap * historical_fraction).astype("int64"),
        False,
    )
    for name, f in pred.items():
        for lev, frac in zip(f["levels"], f["frac"]):
            label = f"{name}_{lev * 100:g}"
            target = (frac * capacity).astype("int64")
            run(label, target)
            event_target = (frac * event_cap).astype("int64")
            run(name + "_event_" + f"{lev * 100:g}", event_target)
            if lev == 0.05:
                run(name + "_event_5_hold", event_target, False)
                run(label + "_hold", target, False)
                run(label + "_early", (frac * early).astype("int64"))
                run(label + "_raw", (frac * b.cash).astype("int64"))
    accounts = pd.concat(details, ignore_index=True)
    accounts.to_csv(DEST / "accounts.csv", index=False)
    pd.concat(daily, ignore_index=True).to_parquet(DEST / "daily.parquet", index=False)
    rng = np.random.default_rng(SEED)
    ix = rng.integers(0, 20, (10000, 20))

    def ci(arr):
        pair = np.asarray(arr).reshape(2, 20).sum(axis=0)
        return np.quantile(pair[ix].sum(axis=1), [0.025, 0.975])

    rows = []
    ref = accounts[accounts.strategy == "ewma"].extra_gain.values
    simple = accounts[accounts.strategy == "empirical_event_5"].extra_gain.values
    for name, z in accounts.groupby("strategy", sort=False):
        assert (z.account.values == b.ids).all()
        lo, hi = ci(z.extra_gain)
        diff_lo, diff_hi = ci(z.extra_gain - ref)
        elo, ehi = ci(z.extra_gain - simple)
        rows.append(
            dict(
                strategy=name,
                delta_empirical_event=z.extra_gain.sum() - simple.sum(),
                event_lo=elo,
                event_hi=ehi,
                **summarize(z),
                gain_lo=lo,
                gain_hi=hi,
                delta_ewma=z.extra_gain.sum() - ref.sum(),
                delta_lo=diff_lo,
                delta_hi=diff_hi,
                fees_after_exit=(z.fees + z.exit_fee).sum(),
                first_buy=z.first_buy.min(),
                original_fees=b.original_fees.sum() / UNIT,
            )
        )
    summary = pd.DataFrame(rows)
    summary["customer_mean_change"] = summary.extra_gain / len(b.ids)
    summary["total_commissions"] = summary.original_fees + summary.fees
    summary["unchanged"] = len(b.ids) - summary.winners - summary.losers
    summary["pareto"] = False
    subset = summary[
        ~summary.strategy.str.endswith(("_hold", "_raw", "_early"))
        & (summary.unfunded == 0)
    ]
    values = subset[
        ["extra_gain", "fees", "mdd", "need_sale", "pre_sale_gap", "losers"]
    ].values * [1, 1, 1, -1, -1, -1]
    summary.loc[subset.index, "pareto"] = [
        not ((values >= v).all(axis=1) & (values > v).any(axis=1)).any() for v in values
    ]
    summary.to_csv(DEST / "summary.csv", index=False)
    print(
        summary.loc[
            summary.strategy.str.endswith("_5")
            | summary.strategy.isin(["original", "ewma", "minimum"]),
            [
                "strategy",
                "extra_gain",
                "fees",
                "need_sale",
                "gap",
                "winners",
                "losers",
                "mdd",
                "gain_lo",
                "gain_hi",
            ],
        ]
        .round(2)
        .to_string(index=False)
    )
    comparisons = []
    for left, right in [
        ("lgb", "history"),
        ("lgb", "lgb_no_bias"),
        ("lgb_persona", "lgb_pair_base"),
        ("lgb_cross", "history"),
        ("cat", "history"),
        ("forest", "history"),
    ]:
        err = ((predictions[left] - event) ** 2 - (predictions[right] - event) ** 2)[
            valid
        ]
        pair = err.groupby(predictions.account[valid]).mean().sort_index()
        lo, hi = ci(pair / len(pair))
        comparisons.append(
            {
                "left": left,
                "right": right,
                "mean_brier_delta": pair.mean(),
                "lo": lo,
                "hi": hi,
            }
        )
    pd.DataFrame(comparisons).to_csv(DEST / "paired.csv", index=False)


if __name__ == "__main__":
    train_all(NAMES)
    analyze()
