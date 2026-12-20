"""
disposition.py
================

Disposition-effect analysis for the AI-agent trading research system.

The disposition effect is the classic retail-investor bias of selling
winning positions too early and holding losing positions too long. The
canonical summary statistic is:

    DE = P(Sell | unrealized Gain) - P(Sell | unrealized Loss)

A positive DE means the agent is more willing to realize gains than
losses -- the retail-like pattern. This module computes that statistic
from agent decision logs and, critically, reports **cluster-robust**
inference rather than treating every decision row as an independent
sample (see sinopac/bias/common.py for why that matters here: the
same agent is observed repeatedly, so naive standard errors understate
uncertainty).

Expected input schema
----------------------
A `pandas.DataFrame`, one row per "had an open position and decided"
observation, with (at least) these columns:

    agent_id              str   -- which agent made the decision
    date                  str/date-like -- simulation date (ISO-8601)
    ticker                str   -- security ticker
    position_pnl_status   str   -- 'gain' or 'loss' (unrealized P&L sign
                                    at the moment of the decision)
    action                str   -- 'sell' or 'hold'

Optional:
    cluster_id            str   -- explicit cluster key to use instead of
                                    agent_id (e.g. a scenario id), when the
                                    experimental design clusters on
                                    something other than the agent.

Rows are assumed to already be restricted to decision points where the
agent held an open position in `ticker` -- the disposition effect is only
defined conditional on holding a position that could be sold. Filtering
to "has an open position" is the caller's responsibility (it depends on
the banking/ledger schema, which this module does not touch).
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional

import numpy as np
import pandas as pd
from scipy.stats import chi2_contingency

from .common import (
    ClusteredLogitResult,
    LinearProbabilityResult,
    fit_clustered_logit_diff,
    fit_linear_probability_diff,
    require_columns,
    wilson_ci,
)

REQUIRED_COLUMNS = ["agent_id", "date", "ticker", "position_pnl_status", "action"]
VALID_PNL_STATUS = {"gain", "loss"}
VALID_ACTIONS = {"sell", "hold"}


def validate_disposition_data(df: pd.DataFrame) -> pd.DataFrame:
    """Validate and normalize a disposition-effect input frame.

    Returns a copy with `position_pnl_status` and `action` lower-cased and
    restricted to the two valid categories; raises ValueError on any
    unexpected value so silent miscoding of gain/loss or sell/hold cannot
    corrupt downstream statistics.
    """
    require_columns(df, REQUIRED_COLUMNS, "disposition input")
    out = df.copy()
    out["position_pnl_status"] = out["position_pnl_status"].str.lower()
    out["action"] = out["action"].str.lower()

    bad_pnl = set(out["position_pnl_status"].unique()) - VALID_PNL_STATUS
    if bad_pnl:
        raise ValueError(f"position_pnl_status has invalid values: {bad_pnl}")
    bad_action = set(out["action"].unique()) - VALID_ACTIONS
    if bad_action:
        raise ValueError(f"action has invalid values: {bad_action}")

    if out.empty:
        raise ValueError("disposition input has no rows")

    return out


@dataclass
class ProportionSummary:
    p_sell_gain: float
    p_sell_loss: float
    diff: float
    n_gain: int
    n_loss: int
    n_sell_gain: int
    n_sell_loss: int
    ci_gain: tuple[float, float]
    ci_loss: tuple[float, float]


def compute_proportions(df: pd.DataFrame) -> ProportionSummary:
    """Point estimates of P(Sell|Gain), P(Sell|Loss) and their difference,
    with Wilson confidence intervals on each marginal proportion (these
    marginal CIs do NOT account for clustering -- use
    `cluster_robust_diff` for a clustering-aware CI on the *difference*).
    """
    df = validate_disposition_data(df)

    gain = df[df["position_pnl_status"] == "gain"]
    loss = df[df["position_pnl_status"] == "loss"]

    n_gain, n_loss = len(gain), len(loss)
    if n_gain == 0 or n_loss == 0:
        raise ValueError(
            "need at least one 'gain' observation and one 'loss' observation"
        )

    n_sell_gain = int((gain["action"] == "sell").sum())
    n_sell_loss = int((loss["action"] == "sell").sum())

    p_sell_gain = n_sell_gain / n_gain
    p_sell_loss = n_sell_loss / n_loss

    return ProportionSummary(
        p_sell_gain=p_sell_gain,
        p_sell_loss=p_sell_loss,
        diff=p_sell_gain - p_sell_loss,
        n_gain=n_gain,
        n_loss=n_loss,
        n_sell_gain=n_sell_gain,
        n_sell_loss=n_sell_loss,
        ci_gain=wilson_ci(n_sell_gain, n_gain),
        ci_loss=wilson_ci(n_sell_loss, n_loss),
    )


@dataclass
class ChiSquareResult:
    chi2: float
    p_value: float
    dof: int
    contingency_table: pd.DataFrame
    warning: str = (
        "Naive chi-square test assumes every row is an INDEPENDENT sample. "
        "Decision rows from the same agent/scenario are correlated, so this "
        "p-value is only a supplementary/diagnostic statistic -- the "
        "primary inference should come from cluster_robust_diff()."
    )


def naive_chi_square_test(df: pd.DataFrame) -> ChiSquareResult:
    """Chi-square test of independence between action and pnl status,
    treating every row as independent. Provided for comparison only --
    see the warning attached to the result.
    """
    df = validate_disposition_data(df)
    table = pd.crosstab(df["position_pnl_status"], df["action"])
    # Ensure both action columns exist even if one is entirely absent.
    for col in ("sell", "hold"):
        if col not in table.columns:
            table[col] = 0
    table = table[["sell", "hold"]]
    chi2, p, dof, _ = chi2_contingency(table)
    return ChiSquareResult(chi2=float(chi2), p_value=float(p), dof=int(dof), contingency_table=table)


@dataclass
class DispositionClusterResult:
    proportions: ProportionSummary
    lpm: LinearProbabilityResult
    logit: ClusteredLogitResult
    chi_square: ChiSquareResult
    cluster_col: str


def cluster_robust_diff(
    df: pd.DataFrame,
    cluster_col: Optional[str] = None,
    alpha: float = 0.05,
) -> DispositionClusterResult:
    """Primary entry point: estimate DE = P(Sell|Gain) - P(Sell|Loss) with
    cluster-robust inference.

    Parameters
    ----------
    df : disposition input frame (see module docstring for schema).
    cluster_col : column to cluster standard errors on. Defaults to
        'cluster_id' if present in `df`, else 'agent_id'. Decisions made
        by the same agent (or within the same scenario, if clustering on
        scenario) are treated as correlated draws rather than independent
        samples.
    alpha : significance level for confidence intervals.

    Returns
    -------
    DispositionClusterResult bundling:
      - proportions: plain point estimates + marginal Wilson CIs
      - lpm: linear-probability-model cluster-robust estimate of the
        difference (primary quantitative result -- coef == P(Sell|Gain) -
        P(Sell|Loss) exactly, se/CI/p are cluster-robust)
      - logit: cluster-robust logistic regression (odds-ratio framing,
        robustness check)
      - chi_square: naive diagnostic only (see its attached warning)
    """
    df = validate_disposition_data(df)

    if cluster_col is None:
        cluster_col = "cluster_id" if "cluster_id" in df.columns else "agent_id"
    if cluster_col not in df.columns:
        raise ValueError(f"cluster_col '{cluster_col}' not found in input data")

    proportions = compute_proportions(df)
    chi_sq = naive_chi_square_test(df)

    outcome = (df["action"] == "sell").astype(float)
    treatment = (df["position_pnl_status"] == "gain").astype(float)
    cluster = df[cluster_col]

    lpm = fit_linear_probability_diff(outcome, treatment, cluster=cluster, alpha=alpha)
    logit = fit_clustered_logit_diff(outcome, treatment, cluster=cluster, alpha=alpha)

    return DispositionClusterResult(
        proportions=proportions,
        lpm=lpm,
        logit=logit,
        chi_square=chi_sq,
        cluster_col=cluster_col,
    )


def summarize(result: DispositionClusterResult) -> str:
    """Human-readable one-paragraph summary of a DispositionClusterResult."""
    p = result.proportions
    lpm = result.lpm
    return (
        f"P(Sell|Gain)={p.p_sell_gain:.3f} (n={p.n_gain}), "
        f"P(Sell|Loss)={p.p_sell_loss:.3f} (n={p.n_loss}); "
        f"disposition effect (LPM diff, cluster-robust on '{result.cluster_col}', "
        f"{result.lpm.n_clusters} clusters) = {lpm.coef:.3f} "
        f"[95% CI {lpm.ci_low:.3f}, {lpm.ci_high:.3f}], p={lpm.p_value:.4f}."
    )
