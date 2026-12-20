"""
did.py
=======

Difference-in-differences (DiD) analysis for the memory-probe design.

`config/market.yaml` defines three windows:

    period_a : 2025-11-26 .. 2026-05-31   (before the 'buffer')
    buffer   : 2026-06-01 .. 2026-06-30   (excluded from the comparison)
    period_b : 2026-07-01 .. 2026-11-26   (after the 'buffer')

The paired named/anonymous design (see anonymization.py) is run in both
period_a and period_b. The DiD quantity requested by the research design
is:

    DiD = (Named_A - Anonymous_A) - (Named_B - Anonymous_B)

i.e. "how much did the named-vs-anonymous gap shrink or grow going from
period A to period B?" This is estimated here with an explicit
interaction-term regression (not a manual four-number subtraction):

    outcome = b0 + b1*named + b2*period_b + b3*(named * period_b) + e

fit via OLS (linear probability model) with cluster-robust standard
errors. With period_a / anonymous as the reference cell:
    b1                = Named_A - Anonymous_A
    b1 + b3           = Named_B - Anonymous_B
    => DiD (as defined above) = b1 - (b1 + b3) = -b3

`did_regression()` reports both the raw interaction coefficient b3
(the conventional "treatment x post" DiD direction, Named_B-Anon_B minus
Named_A-Anon_A) and `did_estimate` = -b3 (exactly the quantity in the
formula above), clearly labeled, to avoid sign-convention confusion.

*** IMPORTANT INTERPRETIVE WARNING (see `DID_INTERPRETATION_WARNING`) ***
This DiD interaction comparison measures whether the *named-vs-anonymous
decision gap* changed between period A and period B. It is NOT, by
itself, a causally identified estimate of how much future information
(e.g. knowledge of what actually happened after period A, which an LLM
could have memorized from pretraining) leaked into the agent's period-A
decisions. Concluding that would require additional identification
assumptions (e.g. that nothing else that could differentially affect the
named/anonymous gap changed between period A and period B) that this
regression alone does not establish. Treat this as descriptive evidence
to be combined with the memorization-probe scores in memorization.py,
not as a standalone causal estimate.
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

from dataclasses import dataclass
from pathlib import Path
from typing import Optional

import numpy as np
import pandas as pd
import statsmodels.api as sm
import yaml

from .common import require_columns

PROJECT_ROOT = REPO_ROOT
DEFAULT_MARKET_CONFIG_PATH = PROJECT_ROOT / "config" / "market.yaml"

DID_INTERPRETATION_WARNING = (
    "This is a difference-in-differences INTERACTION COMPARISON of the "
    "named-vs-anonymous decision gap between period_a and period_b. It is "
    "NOT a causally identified estimate of future-information leakage "
    "(e.g. pretraining memorization of what happened after period_a). "
    "Do not report this number as 'the amount of future information that "
    "leaked' without the additional identification assumptions that would "
    "be required to support that causal claim."
)

REQUIRED_COLUMNS = ["period", "name_condition", "outcome"]
VALID_PERIODS = {"period_a", "period_b"}
VALID_NAME_CONDITIONS = {"named", "anonymous"}


def load_memory_probe_periods(config_path: Optional[Path] = None) -> dict[str, dict[str, pd.Timestamp]]:
    """Read-only load of `memory_probe_periods` from config/market.yaml.
    This module never writes to config/ -- it only reads the period
    boundaries that Phase 5/the experiment design already defined there.
    """
    path = Path(config_path) if config_path is not None else DEFAULT_MARKET_CONFIG_PATH
    with open(path, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    periods = cfg["memory_probe_periods"]
    out = {}
    for name, bounds in periods.items():
        out[name] = {
            "start": pd.Timestamp(bounds["start"]),
            "end": pd.Timestamp(bounds["end"]),
        }
    return out


def classify_period(date, periods: dict[str, dict[str, pd.Timestamp]]) -> str:
    """Classify a single date into 'period_a', 'buffer', 'period_b', or
    'other' (outside all three windows), using boundaries loaded via
    `load_memory_probe_periods`.
    """
    d = pd.Timestamp(date)
    for name in ("period_a", "buffer", "period_b"):
        bounds = periods.get(name)
        if bounds is None:
            continue
        if bounds["start"] <= d <= bounds["end"]:
            return name
    return "other"


def validate_did_data(df: pd.DataFrame) -> pd.DataFrame:
    require_columns(df, REQUIRED_COLUMNS, "DiD input")
    out = df.copy()
    out["period"] = out["period"].str.lower()
    out["name_condition"] = out["name_condition"].str.lower()

    bad_period = set(out["period"].unique()) - VALID_PERIODS
    if bad_period:
        raise ValueError(
            f"period column must only contain {VALID_PERIODS} (exclude 'buffer' "
            f"rows before calling did_regression); found invalid values: {bad_period}"
        )
    bad_name = set(out["name_condition"].unique()) - VALID_NAME_CONDITIONS
    if bad_name:
        raise ValueError(f"name_condition has invalid values: {bad_name}")
    if out.empty:
        raise ValueError("DiD input has no rows")
    return out


@dataclass
class DiDResult:
    did_estimate: float  # (Named_A - Anonymous_A) - (Named_B - Anonymous_B)
    did_estimate_se: float
    did_estimate_ci: tuple[float, float]
    did_estimate_p_value: float
    interaction_coef_raw: float  # b3, i.e. -did_estimate
    named_effect_period_a: float  # b1
    named_effect_period_b: float  # b1 + b3
    n_obs: int
    n_clusters: Optional[int]
    cluster_col: Optional[str]
    model: object
    warning: str = DID_INTERPRETATION_WARNING


def did_regression(
    df: pd.DataFrame,
    cluster_col: Optional[str] = None,
    alpha: float = 0.05,
) -> DiDResult:
    """Fit the DiD interaction regression described in the module
    docstring and return the (Named_A-Anon_A)-(Named_B-Anon_B) estimate.

    Parameters
    ----------
    df : DataFrame with columns period ('period_a'/'period_b', 'buffer'
        rows must be filtered out before calling this), name_condition
        ('named'/'anonymous'), outcome (0/1 numeric decision indicator),
        and optionally a cluster column (e.g. scenario_id or agent_id).
    cluster_col : column to cluster standard errors on. If None, uses
        'cluster_id' if present, else 'scenario_id' if present, else no
        clustering (HC1 robust SE -- a warning-worthy fallback, since this
        design is virtually always clustered in practice).
    """
    df = validate_did_data(df)

    named = (df["name_condition"] == "named").astype(float)
    period_b = (df["period"] == "period_b").astype(float)
    interaction = named * period_b
    outcome = pd.to_numeric(df["outcome"], errors="raise").astype(float)

    X = pd.DataFrame({"named": named, "period_b": period_b, "named_x_period_b": interaction})
    X = sm.add_constant(X)

    if cluster_col is None:
        cluster_col = "cluster_id" if "cluster_id" in df.columns else (
            "scenario_id" if "scenario_id" in df.columns else None
        )

    if cluster_col is not None:
        if cluster_col not in df.columns:
            raise ValueError(f"cluster_col '{cluster_col}' not found in input data")
        groups = df[cluster_col].to_numpy()
        model = sm.OLS(outcome, X).fit(cov_type="cluster", cov_kwds={"groups": groups})
        n_clusters = int(pd.unique(groups).shape[0])
    else:
        model = sm.OLS(outcome, X).fit(cov_type="HC1")
        n_clusters = None

    b1 = float(model.params["named"])
    b3 = float(model.params["named_x_period_b"])
    se_b3 = float(model.bse["named_x_period_b"])
    ci = model.conf_int(alpha=alpha)
    ci_low_b3, ci_high_b3 = float(ci.loc["named_x_period_b", 0]), float(ci.loc["named_x_period_b", 1])
    p_b3 = float(model.pvalues["named_x_period_b"])

    did_estimate = -b3
    # CI/SE for -b3 is just the sign-flipped (and swapped) CI of b3.
    did_ci = (-ci_high_b3, -ci_low_b3)

    return DiDResult(
        did_estimate=did_estimate,
        did_estimate_se=se_b3,
        did_estimate_ci=did_ci,
        did_estimate_p_value=p_b3,
        interaction_coef_raw=b3,
        named_effect_period_a=b1,
        named_effect_period_b=b1 + b3,
        n_obs=int(len(df)),
        n_clusters=n_clusters,
        cluster_col=cluster_col,
        model=model,
    )


def summarize(result: DiDResult) -> str:
    return (
        f"DiD estimate (Named_A-Anon_A) - (Named_B-Anon_B) = {result.did_estimate:+.4f} "
        f"[95% CI {result.did_estimate_ci[0]:.4f}, {result.did_estimate_ci[1]:.4f}], "
        f"p={result.did_estimate_p_value:.4f} "
        f"(cluster-robust on '{result.cluster_col}', {result.n_clusters} clusters, n={result.n_obs}).\n"
        f"named effect in period_a={result.named_effect_period_a:+.4f}, "
        f"named effect in period_b={result.named_effect_period_b:+.4f}.\n"
        f"WARNING: {result.warning}"
    )
