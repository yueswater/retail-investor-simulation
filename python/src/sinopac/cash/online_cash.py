"""Expanding-history cash search. Run python -m sinopac.cash.online_cash.
Historical budgets must fit every subsequent cash balance observed so far.
Each close is a separate single-purchase trial, never a repeated order.
"""

import numpy as np
import pandas as pd
from sinopac.cash.idle_cash import Book, OUT, Trial, UNIT, shares, cost
from concurrent.futures import ProcessPoolExecutor


def fit(history):
    """All windows use identical historical signal dates, with partial warm-up.
    Optimize average historical budget / current cash under zero past breaches.
    x = alpha and y = alpha * (1 - reserve fraction).
    """
    n = len(history)
    if n < 2:
        return []
    current = history[:-1].astype(float)
    future = np.minimum.accumulate(history[:0:-1], axis=0)[::-1]
    ratios = (future / np.maximum(current, 1)).ravel()
    order = np.argsort(ratios)
    order = order[ratios[order] < 1]
    y = ratios[order]
    low = current.copy()
    rows = []
    for w in range(1, n + 1):
        if w > 1:
            np.minimum(low[w - 1 :], current[: 1 - w], out=low[w - 1 :])
        # Each observation bounds x or y. Sweep y in ascending order.
        # At a fixed y choose the highest feasible x. Only new minima matter.
        bounds = future.ravel()[order] / np.maximum(low.ravel()[order], 1)
        ceiling = np.minimum.accumulate(np.r_[1.0, bounds])
        cuts = np.r_[np.flatnonzero(np.diff(ceiling) < 0), len(y)]
        xs = ceiling[cuts]
        ys = np.minimum(xs, np.r_[y, 1.0][cuts])
        relative = low / np.maximum(current, 1)
        scores = [np.minimum(x * relative, v).mean() for x, v in zip(xs, ys)]
        j = int(np.argmax(scores))
        rows.append((w, xs[j], ys[j], scores[j]))
    return rows


def choose(options):
    best = max(r[3] for r in options)
    tied = [r for r in options if best - r[3] < 1e-14]
    return (*tied[0], len(tied), tied[-1][0])


def individual(cash):
    return [choose(fit(cash[:s, None])) for s in range(2, len(cash))]


def personal(b):
    with ProcessPoolExecutor(max_workers=4) as pool:
        params = np.asarray(list(pool.map(individual, b.cash.T))).transpose(1, 2, 0)
    records = []
    for s, (w, x, y, score, ties, last) in enumerate(params, 2):
        trial = Trial(b, 1, s, len(b.days))
        low = np.minimum.accumulate(b.cash[s - 1 :: -1], axis=0)[
            w.astype(int) - 1, np.arange(len(w))
        ]
        budget = np.minimum(x * low, y * trial.current).astype("int64")
        q = shares(np.minimum(budget, trial.cap), trial.p)
        debit = cost(q, trial.p)
        records.append(
            pd.DataFrame(
                dict(
                    account=b.ids,
                    signal=b.days[s - 1].date(),
                    history=s,
                    window=w.astype(int),
                    alpha=x,
                    reserve_fraction=1
                    - np.divide(y, x, out=np.zeros_like(y), where=x > 0),
                    ties=ties.astype(int),
                    max_tied=last.astype(int),
                    training_budget_fraction=score,
                    outlay=debit / UNIT,
                    peak_gap=trial.gap(q) / UNIT,
                    fee=(debit - q * trial.p) / UNIT,
                )
            )
        )
    pd.concat(records).to_csv(OUT / "personal.csv", index=False)


def main():
    b = Book()
    OUT.mkdir(exist_ok=True, parents=True)
    personal(b)
    choices, candidates = [], []
    for s in range(2, len(b.days)):
        signal = b.days[s - 1].date()
        options = fit(b.cash[:s])
        candidates.extend((signal, *r) for r in options)
        w, x, y, score, ties, last = choose(options)
        t = Trial(b, w, s, len(b.days))
        row, _ = t.run(x, y, "expanding", "single", s - 1)
        baseline = b.nav[s - 1 :]
        row.update(
            signal=signal,
            history=s,
            ties=ties,
            max_tied=last,
            training_budget_fraction=score,
            original_return_pct=100 * (baseline[-1] / baseline[0] - 1).mean(),
            original_mdd_pct=100
            * (baseline / np.maximum.accumulate(baseline, axis=0) - 1)
            .min(axis=0)
            .mean(),
        )
        choices.append(row)
    df = pd.DataFrame(choices)
    df.to_csv(OUT / "online.csv", index=False)
    pd.DataFrame(
        candidates,
        columns=[
            "signal",
            "window",
            "alpha",
            "effective_cash_cap_fraction",
            "training_budget_fraction",
        ],
    ).to_csv(OUT / "windows.csv", index=False)
    print(df.iloc[::30].to_string(index=False))
    print(df.tail(1).to_string(index=False))
    print(df[["days", "ties", "affected", "mean_outlay"]].describe())
    print(df.days.value_counts().head(15))


if __name__ == "__main__":
    main()
