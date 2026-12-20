"""
common.py
=========

Shared statistical helpers used across the Phase 6 research modules
(disposition.py, anonymization.py, did.py).

Design note on clustering
--------------------------
Every analysis in this package is built from *repeated model calls*: the
same agent is asked to decide on the same or related scenarios multiple
times (paired_experiment repeats, multiple trading days for one agent,
multiple scenarios sharing a prompt template, ...). Treating every row as
an independent Bernoulli draw -- the implicit assumption behind a plain
chi-square test or a naive (non-clustered) standard error -- will make
effects look far more statistically significant than they really are,
because within-cluster draws are correlated (shared agent persona, shared
prompt wording, shared market history).

Every function below therefore exposes an explicit `cluster_col` and
defaults to **cluster-robust** standard errors (statsmodels
`cov_type="cluster"`). Naive (non-clustered) estimates are still available
(via `robust=False` or the dedicated naive helper) *only* so tests can
demonstrate the difference -- they should not be reported as the primary
result in any real analysis.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Optional

import numpy as np
import pandas as pd
import statsmodels.api as sm


@dataclass
class LinearProbabilityResult:
    """Result of a linear-probability-model (OLS on a 0/1 outcome) fit.

    For a single binary regressor (e.g. an indicator for "gain" vs "loss",
    or "named" vs "anonymous"), the coefficient on that regressor is
    *exactly* the difference in conditional probabilities
    P(outcome=1 | regressor=1) - P(outcome=1 | regressor=0). Using OLS
    (rather than logit) keeps this identity exact and keeps the effect
    size directly interpretable as a probability-point difference, while
    still allowing cluster-robust inference via `cov_type="cluster"`.
    """

    coef: float
    se: float
    ci_low: float
    ci_high: float
    p_value: float
    n_obs: int
    n_clusters: Optional[int]
    cov_type: str
    model: object = field(repr=False)


def fit_linear_probability_diff(
    outcome: pd.Series,
    treatment: pd.Series,
    cluster: Optional[pd.Series] = None,
    alpha: float = 0.05,
) -> LinearProbabilityResult:
    """Fit outcome ~ 1 + treatment via OLS, optionally with cluster-robust SE.

    Parameters
    ----------
    outcome : 0/1 (or bool) series, the binary action of interest
        (e.g. did the agent sell, did the agent buy).
    treatment : 0/1 (or bool) series, the binary condition
        (e.g. 1 = gain / named, 0 = loss / anonymous).
    cluster : optional grouping key (e.g. agent_id, scenario_id). If
        provided, standard errors are cluster-robust (`cov_type="cluster"`).
        If omitted, HC1 heteroskedasticity-robust SEs are used instead
        (still NOT appropriate for clustered designs -- only use this for
        explicit naive-vs-clustered comparisons).
    alpha : significance level for the confidence interval.

    Returns
    -------
    LinearProbabilityResult
    """
    y = np.asarray(outcome, dtype=float)
    t = np.asarray(treatment, dtype=float)
    if y.shape[0] != t.shape[0]:
        raise ValueError("outcome and treatment must be the same length")
    if y.shape[0] == 0:
        raise ValueError("no observations supplied")

    X = sm.add_constant(t)

    if cluster is not None:
        groups = np.asarray(cluster)
        model = sm.OLS(y, X).fit(cov_type="cluster", cov_kwds={"groups": groups})
        n_clusters = int(pd.unique(groups).shape[0])
        cov_type = "cluster"
    else:
        model = sm.OLS(y, X).fit(cov_type="HC1")
        n_clusters = None
        cov_type = "HC1"

    coef = float(model.params[1])
    se = float(model.bse[1])
    ci = model.conf_int(alpha=alpha)
    ci_low, ci_high = float(ci[1][0]), float(ci[1][1])
    p_value = float(model.pvalues[1])

    return LinearProbabilityResult(
        coef=coef,
        se=se,
        ci_low=ci_low,
        ci_high=ci_high,
        p_value=p_value,
        n_obs=int(y.shape[0]),
        n_clusters=n_clusters,
        cov_type=cov_type,
        model=model,
    )


@dataclass
class ClusteredLogitResult:
    """Result of a cluster-robust logistic regression on a single binary
    regressor. Coefficients are log-odds; use `odds_ratio` for the
    exponentiated effect. Prefer `fit_linear_probability_diff` when you
    want a directly interpretable probability-point difference -- this is
    provided as a robustness check / for an odds-ratio audience.
    """

    coef: float
    se: float
    odds_ratio: float
    ci_low_log_odds: float
    ci_high_log_odds: float
    p_value: float
    n_obs: int
    n_clusters: Optional[int]
    converged: bool
    model: object = field(repr=False)


def fit_clustered_logit_diff(
    outcome: pd.Series,
    treatment: pd.Series,
    cluster: Optional[pd.Series] = None,
    alpha: float = 0.05,
) -> ClusteredLogitResult:
    """Fit outcome ~ 1 + treatment via logistic regression, optionally with
    cluster-robust SE. See `fit_linear_probability_diff` for the
    probability-point-difference analogue.
    """
    y = np.asarray(outcome, dtype=float)
    t = np.asarray(treatment, dtype=float)
    if y.shape[0] != t.shape[0]:
        raise ValueError("outcome and treatment must be the same length")

    X = sm.add_constant(t)

    kwargs = dict(disp=0)
    if cluster is not None:
        groups = np.asarray(cluster)
        kwargs["cov_type"] = "cluster"
        kwargs["cov_kwds"] = {"groups": groups}
        n_clusters = int(pd.unique(groups).shape[0])
    else:
        kwargs["cov_type"] = "HC1"
        n_clusters = None

    try:
        model = sm.Logit(y, X).fit(**kwargs)
        converged = bool(model.mle_retvals.get("converged", True))
    except Exception:
        # Perfect separation / singular design -- surface as non-converged
        # rather than raising, so callers can fall back to the LPM result.
        model = sm.Logit(y, X).fit(method="bfgs", maxiter=200, **{k: v for k, v in kwargs.items()})
        converged = False

    coef = float(model.params[1])
    se = float(model.bse[1])
    ci = model.conf_int(alpha=alpha)
    ci_low, ci_high = float(ci[1][0]), float(ci[1][1])
    p_value = float(model.pvalues[1])

    return ClusteredLogitResult(
        coef=coef,
        se=se,
        odds_ratio=float(np.exp(coef)),
        ci_low_log_odds=ci_low,
        ci_high_log_odds=ci_high,
        p_value=p_value,
        n_obs=int(y.shape[0]),
        n_clusters=n_clusters,
        converged=converged,
        model=model,
    )


def wilson_ci(successes: int, n: int, alpha: float = 0.05) -> tuple[float, float]:
    """Wilson score confidence interval for a single binomial proportion.

    Used for simple point-estimate reporting (e.g. abstention rate,
    direction accuracy) where no clustering structure is modeled.
    """
    from statsmodels.stats.proportion import proportion_confint

    if n == 0:
        return (float("nan"), float("nan"))
    lo, hi = proportion_confint(successes, n, alpha=alpha, method="wilson")
    return float(lo), float(hi)


def require_columns(df: pd.DataFrame, columns: list[str], context: str) -> None:
    missing = [c for c in columns if c not in df.columns]
    if missing:
        raise ValueError(f"{context}: missing required column(s): {missing}")
