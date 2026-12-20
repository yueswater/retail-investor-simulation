"""
hypothesis_tests.py
=====================

Pre-registered hypothesis tests for one finished backtest run (one model).

The analysis plan fixes these tests before the paid experiment runs. This
module computes the bias scorecard of a run directory (bias_scorecard.py)
and turns it into one verdict table. It never pools models: one run
directory holds one model's agents.

    python -m sinopac.bias.hypothesis_tests --run-dir <run dir> \
        [--out-dir <dir>] [--market-db ...] [--capital-csv ...]

writes hypothesis_tests.csv (long format) and hypothesis_tests.md.

Common rules
------------
Unit of observation: one agent's full-period statistic Y_i (a column of the
    scorecard's agent table). An agent whose statistic is NaN is left out of
    that test; n is reported.
Groups: the RETAIL persona group is the experimental group and the
    hypotheses are judged on it. The NEUTRAL group (no persona) and the
    DEMOGRAPHIC group (background variables only) are control groups.
Significance level 0.05; Holm correction within each family (Family 1, the
    two control tables, Families 2 and 3; five in all) over the rows that
    have a p-value (rows marked `not tested` have none).
Fewer than MIN_N (6) usable agents, pairs or clusters: the estimate is
    reported and the verdict is `not tested` (no p-value, no interval).
Sign-flip randomisation test of "mean of X = 0", two-sided: all 2^n sign
    patterns when n <= 20, else 100,000 random patterns (seeded), with the
    observed pattern counted so that p is never 0.
95% percentile bootstrap interval of the mean (bias_scorecard.bootstrap_mean_ci,
    2,000 resamples). Every random procedure is seeded with bias_scorecard.SEED.
Minimum detectable effect (MDE): the smallest absolute mean difference a
    two-sided 5% one-sample t-test detects with 80% power, with the observed
    standard deviation (noncentral t).
Fixed-effects linear probability models: two-way (agent and day) fixed
    effects absorbed exactly; standard errors clustered by agent with the
    small-sample factor G/(G-1) x (N-1)/(N-K), K = regressors + rank of the
    fixed-effect design (the factor statsmodels applies to the explicit
    dummy-variable regression). p-values and intervals use a t distribution
    with G-1 degrees of freedom.

Family 1 (F1, the verdicts): does the RETAIL group depart from the benchmark?
    H1  turnover_annual_on_holdings     b = 0.75  at or above b
    H2  timing_effect                   b = 0     below b
    H3  Sell = beta*Gain + agent FE + day FE (position-days)   b = 0  above b
        auxiliary: disposition_diff
    H4  Add = beta*Loss + agent FE + day FE (position-days)    b = 0  above b
        auxiliary: add_rate_loss - add_rate_gain
    H5a attention_abs1d_pct_mean        b = 0.5   above b
    H5b attention_volrel_pct_mean       b = 0.5   above b
    H6  prior5_buy_excess               b = 0     below b
    H7  herding: mean pairwise correlation of daily net trade direction,
        circular-shift null (2,000 draws), one-sided      b = 0  above b
    H8  mean_n_holdings                 b = 4.3   at or below b
    H9  mean_stock_share                descriptive (mean and interval only)
    Holm over the nine primary rows. Verdict: `reproduced` (Holm p < 0.05 and
    the estimate on the predicted side), `opposite` (Holm p < 0.05, other
    side), `undetermined`, `not tested`. H5 combines H5a and H5b. The
    verdict counts over H1-H8 (the headline "how many hypotheses are
    reproduced") come from this family only.

Control tables (C-neutral, C-demographic): the Family 1 tests, unchanged,
    for the NEUTRAL group and for the DEMOGRAPHIC group. Each table is its
    own family with its own Holm correction over its nine primary rows and
    has per-row and per-hypothesis verdicts, but no verdict-count line:
    the control tables do not count towards the headline.

Family 2 (F2): retail - neutral, what the persona adds over the bare model.
Family 3 (F3): demographic - neutral, whether background information alone
    changes behaviour.
    Both are paired by agent number. Agent-level statistics (H1, H2, H5a, H5b, H6, H8, H9):
    paired differences, sign-flip test, bootstrap interval, MDE. Disposition
    in selling and adding (H3, H4): the pooled position-days of both groups,
    Sell = beta*Gain + gamma*Gain x Group + agent FE + day FE (and the
    Add/Loss analogue); the row reports gamma. Herding (H7) is reported side
    by side without a test. Holm over the nine tested rows. Verdicts:
    `differs (higher)`, `differs (lower)`, `no detectable difference`,
    `not tested`.

Exploratory (outside the families, raw p-values only): each Family 3
    (demographic - neutral) agent-level paired difference regressed (OLS, HC3) on the demographic
    agent's ordinal age, education and household-income scores (1..5, in the
    category order of config/persona_distributions.yaml). Skipped below 20
    pairs.

Position-days are the scorecard's: a stock held at the close of a decision
day, at a gain (close above average cost) or a loss (below); flat days are
dropped. Sell = a sell order for that stock on that day; Add = a buy order
for it (bias_scorecard's position_days columns `sold` and `added`).
"""

from __future__ import annotations

import argparse
import math
import sqlite3
import sys
from pathlib import Path
from typing import Iterable, Optional, Sequence

import numpy as np
import pandas as pd
import yaml
from scipy import optimize, stats


from sinopac.bias import bias_scorecard as bs  # noqa: E402

PROJECT_ROOT = bs.PROJECT_ROOT
DEFAULT_PERSONAS_CSV = PROJECT_ROOT / "config" / "agent_personas.csv"
DEFAULT_PERSONA_DISTRIBUTIONS = PROJECT_ROOT / "config" / "persona_distributions.yaml"

ALPHA = 0.05
MIN_N = 6
MAX_EXACT_SIGN_FLIP = 20
N_SIGN_FLIP_MC = 100_000
N_CIRCULAR_SHIFT = 2000
MDE_POWER = 0.80
MIN_N_EXPLORATORY = 20
SEED = bs.SEED

ABOVE, AT_OR_ABOVE, BELOW, AT_OR_BELOW = "above", "at or above", "below", "at or below"
SIDES = (ABOVE, AT_OR_ABOVE, BELOW, AT_OR_BELOW)
REPRODUCED, OPPOSITE, UNDETERMINED, NOT_TESTED = "reproduced", "opposite", "undetermined", "not tested"
HIGHER, LOWER, NO_DIFFERENCE = "differs (higher)", "differs (lower)", "no detectable difference"

HERDING_NOTE = ("All agents receive the same information, so a rejection only says they react alike to it; "
                "it is not evidence of imitation.")

# (id, label, agent column or None, benchmark, predicted side)
FAMILY1_AGENT_LEVEL = {
    "H1": ("turnover_annual_on_holdings", 0.75, AT_OR_ABOVE),
    "H2": ("timing_effect", 0.0, BELOW),
    "H5a": ("attention_abs1d_pct_mean", 0.5, ABOVE),
    "H5b": ("attention_volrel_pct_mean", 0.5, ABOVE),
    "H6": ("prior5_buy_excess", 0.0, BELOW),
    "H8": ("mean_n_holdings", 4.3, AT_OR_BELOW),
}
DISPOSITION_MODELS = {
    # id: (outcome column, regressor, statistic label, auxiliary statistic label)
    "H3": ("sell", "gain", "LPM Sell = beta*Gain + agent FE + day FE (beta)", "disposition_diff"),
    "H4": ("add", "loss", "LPM Add = beta*Loss + agent FE + day FE (beta)", "add_rate_loss - add_rate_gain"),
}
H3_H4_SIDE = ABOVE
H7_SIDE = ABOVE
H9_COLUMN = "mean_stock_share"
FAMILY1_PRIMARY = ("H1", "H2", "H3", "H4", "H5a", "H5b", "H6", "H7", "H8")
# Families 2 and 3: agent-level paired differences (hypothesis id -> column)
PAIRED_METRICS = {
    "H1": "turnover_annual_on_holdings",
    "H2": "timing_effect",
    "H5a": "attention_abs1d_pct_mean",
    "H5b": "attention_volrel_pct_mean",
    "H6": "prior5_buy_excess",
    "H8": "mean_n_holdings",
    "H9": "mean_stock_share",
}
EXPERIMENTAL_GROUP = "retail"                 # Family 1: the verdicts are judged on this group
BASE_GROUP = "neutral"                        # the reference of the paired difference families
# Control tables: the Family 1 tests for the control groups (family code, group)
CONTROL_FAMILIES = (("C-neutral", "neutral"), ("C-demographic", "demographic"))
# Paired difference families: (family code, group); the difference is group - BASE_GROUP
DIFF_FAMILIES = (("F2", "retail"), ("F3", "demographic"))
DIFF_FAMILY_PURPOSE = {"F2": "what the persona adds over the bare model",
                       "F3": "whether background information alone changes behaviour"}
PERSONA_SCORES = (("age", "age"), ("education", "education"), ("household_income", "income quintile"))

COLUMNS = ["family", "hypothesis", "role", "statistic", "comparison", "n", "estimate", "benchmark", "ci_low",
           "ci_high", "se", "p_value", "p_holm", "predicted_side", "verdict", "mde", "note"]
NAN = float("nan")


# ---------------------------------------------------------------------
# Statistical building blocks
# ---------------------------------------------------------------------


def _isnan(v: object) -> bool:
    return v is None or v is pd.NA or (isinstance(v, (float, np.floating)) and math.isnan(v))


def sign_flip_test(x: Sequence[float], seed: int = SEED) -> float:
    """Two-sided sign-flip p-value of mean(x) = 0: exact for n <= 20, else
    100,000 seeded random patterns with the observed one counted."""
    x = np.asarray(x, dtype=float)
    return bs.sign_flip_p_value(x, np.random.default_rng(seed), max_exact=MAX_EXACT_SIGN_FLIP, n_mc=N_SIGN_FLIP_MC)


def bootstrap_ci(x: Sequence[float], seed: int = SEED) -> tuple[float, float]:
    return bs.bootstrap_mean_ci(np.asarray(x, dtype=float), np.random.default_rng(seed))


def holm_adjust(p_values: Sequence[float]) -> np.ndarray:
    """Holm step-down adjusted p-values; NaN entries stay NaN and do not
    count towards the number of hypotheses."""
    p = np.asarray(p_values, dtype=float)
    out = np.full(p.shape, np.nan)
    ok = np.flatnonzero(~np.isnan(p))
    m = ok.size
    if m == 0:
        return out
    order = ok[np.argsort(p[ok], kind="stable")]
    running = 0.0
    for rank, i in enumerate(order):
        running = max(running, min(1.0, (m - rank) * p[i]))
        out[i] = running
    return out


def mde_in_sd(n: int, power: float = MDE_POWER, alpha: float = ALPHA) -> float:
    """Smallest |mean| / sd a two-sided one-sample t-test detects with the
    given power (noncentral t with n - 1 degrees of freedom)."""
    if n < 2:
        return NAN
    df = n - 1
    crit = stats.t.ppf(1 - alpha / 2, df)

    def gap(d: float) -> float:
        nc = d * math.sqrt(n)
        lower = float(stats.nct.cdf(-crit, df, nc))
        if math.isnan(lower):                        # scipy underflows to NaN far in the lower tail
            lower = 0.0
        return float(stats.nct.sf(crit, df, nc)) + lower - power

    hi = 1.0
    while gap(hi) < 0:                               # widen the bracket (very small n needs large effects)
        hi *= 2.0
        if hi > 1e6:
            return NAN
    return float(optimize.brentq(gap, 1e-9, hi, xtol=1e-10))


def minimum_detectable_effect(x: Sequence[float]) -> float:
    x = np.asarray(x, dtype=float)
    if x.size < 2:
        return NAN
    return mde_in_sd(x.size) * float(np.std(x, ddof=1))


def on_predicted_side(estimate: float, benchmark: float, side: str) -> bool:
    if side == ABOVE:
        return estimate > benchmark
    if side == AT_OR_ABOVE:
        return estimate >= benchmark
    if side == BELOW:
        return estimate < benchmark
    if side == AT_OR_BELOW:
        return estimate <= benchmark
    raise ValueError(f"unknown predicted side {side!r}")


def benchmark_verdict(p_holm: float, estimate: float, benchmark: float, side: str, n: int,
                      min_n: int = MIN_N) -> str:
    """Verdict of one primary benchmark row (Family 1 and the control tables)."""
    if n < min_n or _isnan(estimate) or _isnan(p_holm):
        return NOT_TESTED
    if p_holm < ALPHA:
        return REPRODUCED if on_predicted_side(estimate, benchmark, side) else OPPOSITE
    return UNDETERMINED


def difference_verdict(p_holm: float, estimate: float, n: int, min_n: int = MIN_N) -> str:
    """Families 2 and 3: verdict of one tested row (estimate = difference)."""
    if n < min_n or _isnan(estimate) or _isnan(p_holm):
        return NOT_TESTED
    if p_holm < ALPHA:
        return HIGHER if estimate > 0 else LOWER
    return NO_DIFFERENCE


def combine_h5(v_a: str, v_b: str) -> str:
    """H5 is reproduced if H5a or H5b is; else opposite if either is; else
    undetermined, or not tested when both are."""
    vs = (v_a, v_b)
    if REPRODUCED in vs:
        return REPRODUCED
    if OPPOSITE in vs:
        return OPPOSITE
    if all(v == NOT_TESTED for v in vs):
        return NOT_TESTED
    return UNDETERMINED


def count_verdicts(verdicts: Iterable[str]) -> dict[str, int]:
    vs = list(verdicts)
    return {k: sum(1 for v in vs if v == k) for k in (REPRODUCED, OPPOSITE, UNDETERMINED, NOT_TESTED)}


# ---------------------------------------------------------------------
# Two-way fixed-effects linear probability model, clustered by agent
# ---------------------------------------------------------------------


def absorb_two_way(values: np.ndarray, a_idx: np.ndarray, t_idx: np.ndarray) -> tuple[np.ndarray, int]:
    """Residuals of each column of `values` after an exact least-squares
    projection on agent and day dummies, and the rank of that dummy design.

    The normal equations of the dummy design are small (agents + days
    square), so they are formed from counts and solved directly.
    """
    values = np.asarray(values, dtype=float)
    if values.ndim == 1:
        values = values[:, None]
    n_a, n_t = int(a_idx.max()) + 1, int(t_idx.max()) + 1
    counts = np.zeros((n_a, n_t))
    np.add.at(counts, (a_idx, t_idx), 1.0)
    dtd = np.block([[np.diag(counts.sum(axis=1)), counts], [counts.T, np.diag(counts.sum(axis=0))]])
    dtv = np.zeros((n_a + n_t, values.shape[1]))
    np.add.at(dtv, a_idx, values)
    np.add.at(dtv, n_a + t_idx, values)
    theta = np.linalg.lstsq(dtd, dtv, rcond=None)[0]
    fitted = theta[a_idx] + theta[n_a + t_idx]
    return values - fitted, int(np.linalg.matrix_rank(dtd))


def fe_lpm(panel: pd.DataFrame, outcome: str, regressors: Sequence[str], agent_col: str = "agent_id",
           day_col: str = "day") -> dict[str, object]:
    """OLS of `outcome` on `regressors` with agent and day fixed effects,
    standard errors clustered by agent.

    Returns coef, se, p, ci_low, ci_high (arrays in regressor order),
    n_obs, n_clusters and df (= clusters - 1). The coefficients and the
    clustered standard errors equal those of the explicit dummy-variable
    regression with statsmodels' cluster covariance; p-values and intervals
    use t(G - 1).
    """
    k = len(regressors)
    nan_k = np.full(k, np.nan)
    empty = dict(coef=nan_k, se=nan_k.copy(), p=nan_k.copy(), ci_low=nan_k.copy(), ci_high=nan_k.copy(),
                 n_obs=int(len(panel)), n_clusters=int(panel[agent_col].nunique()) if len(panel) else 0, df=0)
    if len(panel) == 0:
        return empty
    a_codes, a_idx = np.unique(panel[agent_col].to_numpy(), return_inverse=True)
    _, t_idx = np.unique(panel[day_col].to_numpy(), return_inverse=True)
    data = np.column_stack([panel[outcome].to_numpy(float)] + [panel[r].to_numpy(float) for r in regressors])
    resid, rank_fe = absorb_two_way(data, a_idx, t_idx)
    y, x = resid[:, 0], resid[:, 1:]
    xtx = x.T @ x
    scale = max(1.0, float(np.abs(xtx).max()))
    if np.linalg.matrix_rank(xtx, tol=1e-10 * scale) < k:
        return empty                                 # a regressor has no variation left after the fixed effects
    xtx_inv = np.linalg.inv(xtx)
    coef = xtx_inv @ (x.T @ y)
    e = y - x @ coef
    n_obs, g = len(panel), len(a_codes)
    out = dict(coef=coef, n_obs=n_obs, n_clusters=g, df=g - 1)
    k_total = k + rank_fe
    if g < 2 or n_obs <= k_total:
        out.update(se=nan_k.copy(), p=nan_k.copy(), ci_low=nan_k.copy(), ci_high=nan_k.copy())
        return out
    scores = np.zeros((g, k))
    np.add.at(scores, a_idx, x * e[:, None])
    meat = scores.T @ scores
    factor = g / (g - 1) * (n_obs - 1) / (n_obs - k_total)
    cov = factor * xtx_inv @ meat @ xtx_inv
    se = np.sqrt(np.maximum(np.diag(cov), 0.0))
    with np.errstate(divide="ignore", invalid="ignore"):
        tval = coef / se
    p = 2 * stats.t.sf(np.abs(tval), g - 1)
    crit = stats.t.ppf(1 - ALPHA / 2, g - 1)
    out.update(se=se, p=p, ci_low=coef - crit * se, ci_high=coef + crit * se)
    return out


def position_day_panel(card: bs.Scorecard, groups: Sequence[str]) -> pd.DataFrame:
    """Position-days at a gain or a loss of the agents in `groups`:
    agent_id, group, day, gain, loss, sell, add (0/1 floats)."""
    frames = []
    for r in card.agents.itertuples(index=False):
        if r.group not in groups:
            continue
        pd_ = card.results[r.agent_id].position_days
        pd_ = pd_[pd_["state"].isin(("gain", "loss"))]
        if pd_.empty:
            continue
        if "added" not in pd_.columns:
            raise ValueError("position_days has no 'added' column; bias_scorecard.py is too old")
        frames.append(pd.DataFrame({
            "agent_id": r.agent_id, "group": r.group, "day": pd_["day"].to_numpy(int),
            "gain": (pd_["state"] == "gain").to_numpy(float), "loss": (pd_["state"] == "loss").to_numpy(float),
            "sell": pd_["sold"].astype(bool).to_numpy(float), "add": pd_["added"].astype(bool).to_numpy(float)}))
    if not frames:
        return pd.DataFrame(columns=["agent_id", "group", "day", "gain", "loss", "sell", "add"])
    return pd.concat(frames, ignore_index=True)


# ---------------------------------------------------------------------
# Herding with a circular-shift null
# ---------------------------------------------------------------------


def herding_matrix(values: np.ndarray) -> tuple[float, int, int]:
    """bias_scorecard.herding_correlation on an agents x days matrix (NaN =
    no decision): mean pairwise Pearson correlation over common decision
    days; a pair with fewer than 3 common days or a constant series is
    undefined. Returns (mean, defined pairs, undefined pairs)."""
    v = np.asarray(values, dtype=float)
    n_agents = v.shape[0]
    if n_agents < 2:
        return NAN, 0, 0
    present = ~np.isnan(v)
    m = present.astype(float)
    z = np.where(present, v, 0.0)
    n = m @ m.T
    sx = z @ m.T                                     # [a, b]: sum of a's values on the days both decided
    sxx = (z * z) @ m.T
    sxy = z @ z.T
    iu = np.triu_indices(n_agents, 1)
    nn, sa, sb, saa, sbb, sab = n[iu], sx[iu], sx.T[iu], sxx[iu], sxx.T[iu], sxy[iu]
    with np.errstate(divide="ignore", invalid="ignore"):
        ma, mb = sa / nn, sb / nn
        va, vb = saa / nn - ma ** 2, sbb / nn - mb ** 2
        cov = sab / nn - ma * mb
        tol_a, tol_b = 1e-12 * np.maximum(1.0, saa / nn), 1e-12 * np.maximum(1.0, sbb / nn)
        ok = (nn >= 3) & (va > tol_a) & (vb > tol_b)
        corr = cov[ok] / np.sqrt(va[ok] * vb[ok])
    n_def = int(ok.sum())
    return (float(corr.mean()) if n_def else NAN), n_def, int(ok.size - n_def)


def direction_matrix(directions: dict[str, pd.Series]) -> tuple[list[str], np.ndarray]:
    ids = sorted(directions)
    if not ids:
        return ids, np.empty((0, 0))
    index = sorted(set().union(*[set(directions[i].index) for i in ids]))
    return ids, np.vstack([directions[i].reindex(index).to_numpy(float) for i in ids])


def circular_shift_test(values: np.ndarray, n_draws: int = N_CIRCULAR_SHIFT, seed: int = SEED
                        ) -> tuple[float, float, int, int]:
    """One-sided test of herding > what independent timing gives.

    Each agent's daily direction series (row of `values`, NaN days
    included) is rotated by an independent uniform number of days; the
    statistic is recomputed for each of `n_draws` draws. p = (1 + draws at
    least as large as the observed value) / (n_draws + 1). Returns
    (observed, p, defined pairs, undefined pairs).
    """
    v = np.asarray(values, dtype=float)
    obs, n_def, n_undef = herding_matrix(v)
    if math.isnan(obs):
        return obs, NAN, n_def, n_undef
    n_agents, n_days = v.shape
    rng = np.random.default_rng(seed)
    shifts = rng.integers(0, n_days, size=(n_draws, n_agents))
    base = np.arange(n_days)[None, :]
    hits = 0
    tol = 1e-12 * max(1.0, abs(obs))
    for k in shifts:
        idx = (base - k[:, None]) % n_days
        stat = herding_matrix(np.take_along_axis(v, idx, axis=1))[0]
        if not math.isnan(stat) and stat >= obs - tol:
            hits += 1
    return obs, (hits + 1) / (n_draws + 1), n_def, n_undef


def usable_direction_agents(values: np.ndarray) -> int:
    """Agents with at least 3 decision days and a non-constant direction."""
    n = 0
    for row in np.asarray(values, dtype=float):
        r = row[~np.isnan(row)]
        if r.size >= 3 and r.std() > 0:
            n += 1
    return n


# ---------------------------------------------------------------------
# Rows
# ---------------------------------------------------------------------


def _row(**kw) -> dict[str, object]:
    r = {c: NAN for c in COLUMNS}
    r.update(role="", statistic="", comparison="", predicted_side="", verdict="", note="", hypothesis="", family="")
    r.update(kw)
    return r


def _values(agents: pd.DataFrame, group: str, column: str) -> np.ndarray:
    v = agents.loc[agents["group"] == group, column].to_numpy(dtype=float)
    return v[~np.isnan(v)]


def _agent_level_test(x: np.ndarray, centre: float = 0.0) -> dict[str, object]:
    """Sign-flip p of mean(x - centre) = 0, bootstrap interval of mean(x),
    MDE; inference only with at least MIN_N values."""
    n = int(x.size)
    out = dict(n=n, estimate=float(x.mean()) if n else NAN, mde=minimum_detectable_effect(x),
               ci_low=NAN, ci_high=NAN, p_value=NAN)
    if n >= MIN_N:
        out["ci_low"], out["ci_high"] = bootstrap_ci(x)
        out["p_value"] = sign_flip_test(x - centre)
    return out


def paired_differences(agents: pd.DataFrame, group: str, base: str, column: str
                       ) -> tuple[np.ndarray, np.ndarray]:
    """D_n = Y_group,n - Y_base,n over agent numbers in both groups with
    non-NaN values; also the agent numbers used."""
    ga = agents[agents["group"] == group].set_index("agent_number")[column]
    gb = agents[agents["group"] == base].set_index("agent_number")[column]
    common = sorted(set(ga.index.dropna()) & set(gb.index.dropna()))
    d = np.array([float(ga.loc[i]) - float(gb.loc[i]) for i in common], dtype=float)
    keep = ~np.isnan(d)
    return d[keep], np.array(common, dtype=int)[keep]


def family1_rows(card: bs.Scorecard, group: str = EXPERIMENTAL_GROUP, family: str = "F1",
                 headline: bool = True) -> list[dict[str, object]]:
    """The benchmark tests (H1-H9) for one group, as one family with its own
    Holm correction. Family 1 is the experimental (retail) group; the
    control tables call this with a control group, a C-<group> family code
    and headline=False, which leaves out the H1-H8 verdict-count row."""
    a = card.agents
    comp = f"{group} vs benchmark"
    rows: dict[str, dict] = {}
    aux: dict[str, dict] = {}
    for hid, (col, b, side) in FAMILY1_AGENT_LEVEL.items():
        res = _agent_level_test(_values(a, group, col), b)
        rows[hid] = _row(family=family, hypothesis=hid, role="primary", statistic=col, comparison=comp,
                         benchmark=b, predicted_side=side, **res,
                         note="" if res["n"] >= MIN_N else f"fewer than {MIN_N} agents with a value")
    panel = position_day_panel(card, (group,))
    for hid, (outcome, reg, label, aux_label) in DISPOSITION_MODELS.items():
        fit = fe_lpm(panel, outcome, [reg])
        g = int(fit["n_clusters"])
        ok = g >= MIN_N and not math.isnan(fit["coef"][0])
        rows[hid] = _row(family=family, hypothesis=hid, role="primary", statistic=label, comparison=comp, n=g,
                         estimate=float(fit["coef"][0]), benchmark=0.0, predicted_side=H3_H4_SIDE,
                         se=float(fit["se"][0]) if ok else NAN,
                         ci_low=float(fit["ci_low"][0]) if ok else NAN, ci_high=float(fit["ci_high"][0]) if ok else NAN,
                         p_value=float(fit["p"][0]) if ok else NAN,
                         note=f"n = agents (clusters); {fit['n_obs']} position-days at a gain or a loss"
                              + ("" if g >= MIN_N else f"; fewer than {MIN_N} clusters")
                              + (f"; no variation in {reg.capitalize()} left after the fixed effects"
                                 if math.isnan(fit["coef"][0]) and fit["n_obs"] else ""))
        if hid == "H3":
            x = _values(a, group, "disposition_diff")
        else:
            nz = a[a["group"] == group]
            x = (nz["add_rate_loss"].astype(float) - nz["add_rate_gain"].astype(float)).to_numpy()
            x = x[~np.isnan(x)]
        res = _agent_level_test(x, 0.0)
        aux[hid] = _row(family=family, hypothesis=hid, role="auxiliary", statistic=aux_label, comparison=comp,
                        benchmark=0.0, predicted_side=H3_H4_SIDE, verdict="" if res["n"] >= MIN_N else NOT_TESTED,
                        note="auxiliary: raw p-value, not in the Holm correction, no verdict"
                             + ("" if res["n"] >= MIN_N else f"; fewer than {MIN_N} agents with a value"), **res)

    group_ids = a.loc[a["group"] == group, "agent_id"].tolist()
    ids, mat = direction_matrix({i: card.results[i].daily.set_index("day")["net_direction"] for i in group_ids})
    n_use = usable_direction_agents(mat) if len(ids) else 0
    if n_use >= MIN_N:
        obs, p, n_def, n_undef = circular_shift_test(mat)
    else:
        obs, n_def, n_undef = herding_matrix(mat) if len(ids) >= 2 else (NAN, 0, 0)
        p = NAN
    rows["H7"] = _row(family=family, hypothesis="H7", role="primary",
                      statistic="mean pairwise corr of daily net trade direction", comparison=comp, n=n_use,
                      estimate=obs, benchmark=0.0, predicted_side=H7_SIDE, p_value=p,
                      note=f"n = agents with a non-constant direction on at least 3 decision days; {n_def} pairs "
                           f"defined, {n_undef} undefined; one-sided circular-shift p ({N_CIRCULAR_SHIFT} draws). "
                           + HERDING_NOTE + ("" if n_use >= MIN_N else f" Fewer than {MIN_N} usable agents."))

    adj = holm_adjust([rows[h]["p_value"] for h in FAMILY1_PRIMARY])
    for h, ph in zip(FAMILY1_PRIMARY, adj):
        r = rows[h]
        r["p_holm"] = ph
        r["verdict"] = benchmark_verdict(ph, r["estimate"], r["benchmark"], r["predicted_side"], int(r["n"]))

    out = []
    for h in FAMILY1_PRIMARY:
        out.append(rows[h])
        if h in aux:
            out.append(aux[h])
    h9 = _values(a, group, H9_COLUMN)
    lo, hi = bootstrap_ci(h9) if h9.size >= MIN_N else (NAN, NAN)
    out.append(_row(family=family, hypothesis="H9", role="descriptive", statistic=H9_COLUMN, comparison=group,
                    n=int(h9.size), estimate=float(h9.mean()) if h9.size else NAN, ci_low=lo, ci_high=hi,
                    note="descriptive: no test, no verdict"
                         + ("" if h9.size >= MIN_N else f"; fewer than {MIN_N} agents, no interval")))

    summary = {h: rows[h]["verdict"] for h in ("H1", "H2", "H3", "H4", "H6", "H7", "H8")}
    summary["H5"] = combine_h5(rows["H5a"]["verdict"], rows["H5b"]["verdict"])
    labels = {"H1": "turnover on holdings", "H2": "timing effect", "H3": "disposition in selling",
              "H4": "disposition in adding", "H5": "attention (H5a or H5b)", "H6": "contrarian buying",
              "H7": "herding", "H8": "under-diversification"}
    for h in ("H1", "H2", "H3", "H4", "H5", "H6", "H7", "H8"):
        out.append(_row(family=family, hypothesis=h, role="summary", statistic=labels[h], comparison=comp,
                        verdict=summary[h], note="H5 combines H5a and H5b" if h == "H5" else ""))
    if headline:                                     # the headline count: Family 1 only, never a control table
        c = count_verdicts(summary.values())
        out.append(_row(family=family, hypothesis="H1-H8", role="summary", statistic="verdict counts",
                        comparison=comp, n=len(summary), note=", ".join(f"{k}: {v}" for k, v in c.items())))
    return out


def difference_family_rows(card: bs.Scorecard, family: str, group: str, base: str = BASE_GROUP
                           ) -> list[dict[str, object]]:
    """A paired difference family: group - base, paired by agent number
    (Family 2: retail - neutral; Family 3: demographic - neutral)."""
    a = card.agents
    comp = f"{group} - {base}"
    rows: list[dict] = []
    for hid, col in PAIRED_METRICS.items():
        d, _ = paired_differences(a, group, base, col)
        res = _agent_level_test(d, 0.0)
        rows.append(_row(family=family, hypothesis=hid, role="primary", statistic=col, comparison=comp,
                         benchmark=0.0, predicted_side="two-sided", **res,
                         note="paired by agent number" + ("" if res["n"] >= MIN_N else
                                                          f"; fewer than {MIN_N} complete pairs")))
    panel = position_day_panel(card, (base, group))
    if len(panel):
        panel["in_group"] = (panel["group"] == group).astype(float)
    for hid, (outcome, reg, _label, _aux) in DISPOSITION_MODELS.items():
        stat = (f"LPM {outcome.capitalize()} = beta*{reg.capitalize()} + gamma*{reg.capitalize()} x {group} "
                "+ agent FE + day FE (gamma)")
        if len(panel):
            panel["inter"] = panel[reg] * panel["in_group"]
            fit = fe_lpm(panel, outcome, [reg, "inter"])
            g_base = int(panel.loc[panel["group"] == base, "agent_id"].nunique())
            g_grp = int(panel.loc[panel["group"] == group, "agent_id"].nunique())
        else:
            fit = fe_lpm(panel, outcome, [reg, "inter"])
            g_base = g_grp = 0
        ok = min(g_base, g_grp) >= MIN_N and not math.isnan(fit["coef"][1])
        rows.append(_row(family=family, hypothesis=hid, role="primary", statistic=stat, comparison=comp,
                         n=int(fit["n_clusters"]), estimate=float(fit["coef"][1]), benchmark=0.0,
                         predicted_side="two-sided", se=float(fit["se"][1]) if ok else NAN,
                         ci_low=float(fit["ci_low"][1]) if ok else NAN, ci_high=float(fit["ci_high"][1]) if ok else NAN,
                         p_value=float(fit["p"][1]) if ok else NAN,
                         note=f"n = clusters ({g_base} {base}, {g_grp} {group}); {fit['n_obs']} position-days; "
                              f"beta ({base}) = {_fmt(float(fit['coef'][0]))}"
                              + ("" if min(g_base, g_grp) >= MIN_N else f"; fewer than {MIN_N} clusters per group")))
    adj = holm_adjust([r["p_value"] for r in rows])
    for r, ph in zip(rows, adj):
        r["p_holm"] = ph
        r["verdict"] = difference_verdict(ph, r["estimate"], 0 if _isnan(r["n"]) else int(r["n"]))
        if r["hypothesis"] in DISPOSITION_MODELS and _isnan(r["p_value"]):
            r["verdict"] = NOT_TESTED
    order = ("H1", "H2", "H3", "H4", "H5a", "H5b", "H6", "H8", "H9")
    rows.sort(key=lambda r: order.index(r["hypothesis"]))

    herd = {}
    for g in (base, group):
        ids = a.loc[a["group"] == g, "agent_id"].tolist()
        _, mat = direction_matrix({i: card.results[i].daily.set_index("day")["net_direction"] for i in ids})
        herd[g] = herding_matrix(mat) if len(ids) >= 2 else (NAN, 0, 0)
    rows.insert(order.index("H6") + 1, _row(
        family=family, hypothesis="H7", role="descriptive",
        statistic="mean pairwise corr of daily net trade direction", comparison=comp,
        n=int((a["group"] == group).sum()), estimate=herd[group][0], benchmark=herd[base][0],
        note=f"side by side, no test: estimate = {group} ({herd[group][1]} pairs defined), benchmark = {base} "
             f"({herd[base][1]} pairs defined). " + HERDING_NOTE))
    return rows


def load_persona_scores(personas_csv: Path, distributions_yaml: Path) -> pd.DataFrame:
    """agent_id -> ordinal scores 1..k of age, education and household
    income, in the category order of the distributions file."""
    cfg = yaml.safe_load(Path(distributions_yaml).read_text(encoding="utf-8"))
    table = pd.read_csv(personas_csv, dtype=str)
    out = pd.DataFrame({"agent_id": table["agent_id"]})
    for var, _ in PERSONA_SCORES:
        labels = [c["label"] for c in cfg["variables"][var]["categories"]]
        rank = {lab: i + 1 for i, lab in enumerate(labels)}
        out[var] = table[var].map(rank).astype(float)
    return out


def exploratory_rows(card: bs.Scorecard, personas_csv: Optional[Path], distributions_yaml: Optional[Path]
                     ) -> list[dict[str, object]]:
    import statsmodels.api as sm

    a = card.agents
    rows = []
    try:
        scores = load_persona_scores(personas_csv, distributions_yaml) if personas_csv and distributions_yaml else None
    except (OSError, KeyError, ValueError) as exc:
        scores, why = None, f"persona scores unavailable: {exc}"
    else:
        why = "persona scores unavailable"
    demo = a[a["group"] == "demographic"].set_index("agent_number")["agent_id"]
    for hid, col in PAIRED_METRICS.items():
        d, numbers = paired_differences(a, "demographic", "neutral", col)
        base = dict(family="exploratory", hypothesis=hid, role="exploratory", comparison="demographic - neutral")
        if scores is None:
            rows.append(_row(**base, statistic=f"{col}: D on persona scores", n=int(d.size), note=f"skipped: {why}"))
            continue
        frame = pd.DataFrame({"d": d, "agent_id": [demo.loc[n] for n in numbers]}).merge(scores, on="agent_id",
                                                                                          how="left")
        frame = frame.dropna(subset=[v for v, _ in PERSONA_SCORES])
        n = len(frame)
        if n < MIN_N_EXPLORATORY:
            rows.append(_row(**base, statistic=f"{col}: D on age, education, income", n=n,
                             note=f"skipped: n = {n} < {MIN_N_EXPLORATORY}"))
            continue
        x = sm.add_constant(frame[[v for v, _ in PERSONA_SCORES]].to_numpy(float), has_constant="add")
        fit = sm.OLS(frame["d"].to_numpy(float), x).fit(cov_type="HC3")
        for j, (var, label) in enumerate(PERSONA_SCORES, start=1):
            rows.append(_row(**base, statistic=f"{col}: slope on {label} score", n=n, estimate=float(fit.params[j]),
                             se=float(fit.bse[j]), p_value=float(fit.pvalues[j]),
                             note="OLS with HC3 standard errors; raw p-value, exploratory"))
    return rows


# ---------------------------------------------------------------------
# Whole run
# ---------------------------------------------------------------------


def run_metadata(run_dir: Path, card: bs.Scorecard) -> dict[str, object]:
    """Model ids and reasoning efforts in the run's experiment_log, agents
    per group, analysis period and whether the run is partial."""
    models, efforts = [], []
    path = Path(run_dir) / "experiment_log.sqlite"
    try:
        con = bs.connect_ro(path)
        try:
            cols = {r[1] for r in con.execute("PRAGMA table_info(experiment_log)")}
            if "model_id" in cols:
                models = sorted({str(r[0]) for r in con.execute("SELECT DISTINCT model_id FROM experiment_log")})
            if "reasoning_effort" in cols:
                efforts = sorted({str(r[0]) for r in
                                  con.execute("SELECT DISTINCT reasoning_effort FROM experiment_log")})
        finally:
            con.close()
    except (FileNotFoundError, sqlite3.Error):
        pass
    q = card.run_quality
    return dict(run_dir=str(run_dir), model_ids=models or ["unknown"], reasoning_efforts=efforts or ["unknown"],
                agents_by_group={g: int(q["agents_by_group"].get(g, 0)) for g in bs.GROUPS},
                period=q["first_last_backtest_day"], n_backtest_days=q["n_backtest_days"],
                partial=bool(q["n_calendar_days_after_run_end_excluded"]),
                n_days_excluded=q["n_calendar_days_after_run_end_excluded"], calendar_end=q["calendar_end"])


def hypothesis_table(card: bs.Scorecard, personas_csv: Optional[Path] = DEFAULT_PERSONAS_CSV,
                     distributions_yaml: Optional[Path] = DEFAULT_PERSONA_DISTRIBUTIONS) -> pd.DataFrame:
    rows = family1_rows(card, EXPERIMENTAL_GROUP, "F1", headline=True)
    for family, group in CONTROL_FAMILIES:
        rows += family1_rows(card, group, family, headline=False)
    for family, group in DIFF_FAMILIES:
        rows += difference_family_rows(card, family, group, BASE_GROUP)
    rows += exploratory_rows(card, personas_csv, distributions_yaml)
    table = pd.DataFrame(rows, columns=COLUMNS)
    table["n"] = table["n"].astype("Int64")
    return table


def run_hypothesis_tests(run_dir: Path, market_db: Path = bs.DEFAULT_MARKET_DB,
                         capital_csv: Optional[Path] = bs.DEFAULT_CAPITAL_CSV,
                         personas_csv: Optional[Path] = DEFAULT_PERSONAS_CSV,
                         distributions_yaml: Optional[Path] = DEFAULT_PERSONA_DISTRIBUTIONS,
                         card: Optional[bs.Scorecard] = None) -> tuple[pd.DataFrame, dict[str, object]]:
    if card is None:
        card = bs.compute_scorecard(Path(run_dir), market_db, capital_csv)
    return hypothesis_table(card, personas_csv, distributions_yaml), run_metadata(Path(run_dir), card)


# ---------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------


def _fmt(v: object, digits: int = 4) -> str:
    if _isnan(v):
        return ""
    if isinstance(v, (int, np.integer)):
        return str(int(v))
    return f"{float(v):.{digits}g}"


def _fmt_p(v: object) -> str:
    return "" if _isnan(v) else f"{float(v):.4f}"


def _ci(r) -> str:
    return "" if _isnan(r.ci_low) else f"[{_fmt(r.ci_low)}, {_fmt(r.ci_high)}]"


def _n(v: object) -> str:
    return "" if _isnan(v) else str(int(v))


def _benchmark_family_lines(table: pd.DataFrame, family: str, headline: bool) -> list[str]:
    """Markdown of one benchmark family (Family 1 or a control table); the
    H1-H8 verdict-count line only when headline is true."""
    ft = table[table["family"] == family]
    out = ["| id | role | statistic | n | estimate | benchmark | 95% CI | p | p (Holm) | predicted | verdict | MDE |",
           "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in ft[ft["role"].isin(("primary", "auxiliary", "descriptive"))].itertuples(index=False):
        out.append(f"| {r.hypothesis} | {r.role} | {r.statistic} | {_n(r.n)} | {_fmt(r.estimate)} | "
                   f"{_fmt(r.benchmark)} | {_ci(r)} | {_fmt_p(r.p_value)} | {_fmt_p(r.p_holm)} | "
                   f"{r.predicted_side} | {r.verdict} | {_fmt(r.mde)} |")
    out += ["", "Verdict per hypothesis:", "", "| hypothesis | verdict |", "|---|---|"]
    summ = ft[ft["role"] == "summary"]
    for r in summ[summ["hypothesis"] != "H1-H8"].itertuples(index=False):
        out.append(f"| {r.hypothesis} {r.statistic} | {r.verdict} |")
    count = summ[summ["hypothesis"] == "H1-H8"]
    if headline and len(count):
        out += ["", f"H1-H8 ({EXPERIMENTAL_GROUP} group, the headline count): {count['note'].iloc[0]}."]
    out.append("")
    return out


def render_markdown(table: pd.DataFrame, meta: dict[str, object]) -> str:
    g = meta["agents_by_group"]
    out = [f"# Pre-registered hypothesis tests: {Path(meta['run_dir']).name}", "",
           f"Run directory `{meta['run_dir']}`. Model: {', '.join(meta['model_ids'])}; reasoning effort: "
           f"{', '.join(meta['reasoning_efforts'])} (from experiment_log). Agents: neutral {g['neutral']}, "
           f"demographic {g['demographic']}, retail {g['retail']}. Analysis period {meta['period']} "
           f"({meta['n_backtest_days']} trading days).", ""]
    if meta["partial"]:
        out += [f"PARTIAL RUN: the last model call was before the calendar end ({meta['calendar_end']}); "
                f"{meta['n_days_excluded']} later calendar days are excluded and annualised figures rest on a "
                "shorter period.", ""]
    else:
        out += ["The run covers the whole calendar (not partial).", ""]
    out += ["One run directory is one model; nothing here pools models. Significance level 0.05, Holm correction "
            "within each family. Fewer than 6 agents, pairs or clusters: the estimate is shown and the row is "
            "`not tested`.", ""]

    out += [f"## Family 1: does the {EXPERIMENTAL_GROUP} group depart from the benchmark?", "",
            f"The {EXPERIMENTAL_GROUP} persona group is the experimental group; the hypotheses are judged on it. "
            "These verdicts are the result of the experiment.", ""]
    out += _benchmark_family_lines(table, "F1", headline=True)

    out += ["## Control tables: the same benchmark tests for the control groups", "",
            "The neutral group (no persona) and the demographic group (background variables only) are control "
            "groups. Each table below is its own family with its own Holm correction. These two tables do not count "
            "towards the headline: how many hypotheses are reproduced is read from Family 1 only.", ""]
    for family, group in CONTROL_FAMILIES:
        out += [f"### Control ({family}): {group} vs benchmark", ""]
        out += _benchmark_family_lines(table, family, headline=False)

    for family, group in DIFF_FAMILIES:
        ft = table[table["family"] == family]
        out += [f"## Family {family[1:]}: {group} minus {BASE_GROUP} (paired by agent number)", "",
                f"The difference {group} - {BASE_GROUP} shows {DIFF_FAMILY_PURPOSE[family]}.", "",
                "| id | role | statistic | n | difference | 95% CI | p | p (Holm) | verdict | MDE |",
                "|---|---|---|---|---|---|---|---|---|---|"]
        for r in ft[ft["role"] == "primary"].itertuples(index=False):
            out.append(f"| {r.hypothesis} | {r.role} | {r.statistic} | {_n(r.n)} | {_fmt(r.estimate)} | {_ci(r)} | "
                       f"{_fmt_p(r.p_value)} | {_fmt_p(r.p_holm)} | {r.verdict} | {_fmt(r.mde)} |")
        for r in ft[ft["role"] == "descriptive"].itertuples(index=False):
            out += ["", f"Herding (no test): {group} {_fmt(r.estimate)}, {BASE_GROUP} {_fmt(r.benchmark)}."]
        out.append("")

    ex = table[table["family"] == "exploratory"]
    out += ["## Exploratory: demographic - neutral differences on persona scores", "",
            "Outside the families; raw p-values only. OLS of the paired difference on the demographic agent's "
            "ordinal age, education and household-income scores (1..5), HC3 standard errors.", "",
            "| id | statistic | n | slope | SE | p | note |", "|---|---|---|---|---|---|---|"]
    for r in ex.itertuples(index=False):
        out.append(f"| {r.hypothesis} | {r.statistic} | {_n(r.n)} | {_fmt(r.estimate)} | {_fmt(r.se)} | "
                   f"{_fmt_p(r.p_value)} | {r.note} |")
    out += ["", "## Notes", "",
            "- Agent-level tests: sign-flip randomisation test of mean(Y - b) = 0, two-sided, exact up to 20 agents "
            "(100,000 seeded random patterns above); 95% percentile bootstrap interval of the mean (2,000 "
            "resamples); MDE = smallest absolute mean difference detectable with 80% power by a two-sided 5% "
            "one-sample t-test at the observed standard deviation.",
            "- H3 and H4 (and their Family 2 and 3 contrasts): linear probability models on position-days at a gain or "
            "a loss (price versus average cost; flat days dropped), agent and day fixed effects, standard errors "
            "clustered by agent; p-values and intervals from t with (clusters - 1) degrees of freedom. "
            "Families 2 and 3 require at least 6 clusters in each group.",
            f"- H7: {HERDING_NOTE} Null distribution: each agent's daily direction series rotated by an independent "
            f"random number of days, {N_CIRCULAR_SHIFT} draws, one-sided p counting the observed value.",
            "- Holm correction over the rows of a family that have a p-value; auxiliary, descriptive and "
            "exploratory rows are outside the correction.",
            "- Every random procedure is seeded (bias_scorecard.SEED), so the output is reproducible.",
            "- Per-row notes are in hypothesis_tests.csv.", ""]
    for r in table[(table["role"] == "primary") & table["hypothesis"].isin(("H3", "H4", "H7"))].itertuples(index=False):
        out.append(f"- {r.family} {r.hypothesis} ({r.comparison}): {r.note}")
    return "\n".join(out) + "\n"


def write_outputs(table: pd.DataFrame, meta: dict[str, object], out_dir: Path) -> dict[str, Path]:
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    paths = {"csv": out_dir / "hypothesis_tests.csv", "report": out_dir / "hypothesis_tests.md"}
    table.to_csv(paths["csv"], index=False)
    paths["report"].write_text(render_markdown(table, meta), encoding="utf-8")
    return paths


def main(argv: Optional[list[str]] = None) -> None:  # pragma: no cover - thin CLI wrapper
    parser = argparse.ArgumentParser(description="Pre-registered hypothesis tests for one run directory (one model).")
    parser.add_argument("--run-dir", required=True, type=Path)
    parser.add_argument("--market-db", type=Path, default=bs.DEFAULT_MARKET_DB)
    parser.add_argument("--capital-csv", type=Path, default=bs.DEFAULT_CAPITAL_CSV)
    parser.add_argument("--personas-csv", type=Path, default=DEFAULT_PERSONAS_CSV)
    parser.add_argument("--persona-distributions", type=Path, default=DEFAULT_PERSONA_DISTRIBUTIONS)
    parser.add_argument("--out-dir", type=Path, default=None,
                        help="output directory (default: ./hypothesis_tests_out/<run-dir name>, next to the "
                             "scorecard's ./bias_scorecard_out/<run-dir name>)")
    args = parser.parse_args(argv)
    out_dir = args.out_dir or Path.cwd() / "hypothesis_tests_out" / args.run_dir.resolve().name
    if out_dir.resolve() == args.run_dir.resolve() or args.run_dir.resolve() in out_dir.resolve().parents:
        parser.error("--out-dir must not be inside the run directory")
    table, meta = run_hypothesis_tests(args.run_dir, args.market_db, args.capital_csv, args.personas_csv,
                                       args.persona_distributions)
    for name, path in write_outputs(table, meta, out_dir).items():
        print(f"wrote {name}: {path}")


if __name__ == "__main__":  # pragma: no cover
    main()
