"""
anonymization.py
==================

Named-vs-anonymous stock effect analysis.

Research question: does revealing the real stock name/ticker (vs. an
anonymized label like "Stock #42") change the agent's decisions, holding
the underlying price/fundamental scenario fixed?

This is a **paired** design by construction: `config/experiments.yaml`'s
paired_experiment generates the same (scenario, pnl_condition, repeat)
combination under both `named` and `anonymous` presentation. Comparing
the two groups with an unpaired/independent-samples test (e.g. a plain
two-sample t-test or an unpaired chi-square) throws away the pairing and
is the wrong tool here -- it is exactly the mistake this module is
written to avoid. Instead we provide:

  1. McNemar's test on the matched 2x2 table (named decision vs.
     anonymous decision for the *same* scenario/repeat) -- the standard
     paired test for a binary outcome.
  2. A cluster-robust linear-probability-model / logistic regression of
     outcome ~ name_condition, clustered on `scenario_id` (so repeated
     observations of the same scenario across repeats/agents are not
     treated as independent) -- lets us also get an effect size and CI
     rather than only a p-value.

Expected input schema
----------------------
One row per (scenario, condition, repeat, agent) decision:

    scenario_id     str/int -- identifies the underlying market scenario;
                               this is the PAIRING key (same scenario_id
                               must appear once under 'named' and once
                               under 'anonymous', for a given
                               pnl_condition/repeat_index/agent_id).
    name_condition  str     -- 'named' or 'anonymous'
    action          str     -- 'buy', 'sell', or 'hold'
    agent_id        str     -- optional but recommended
    pnl_condition   str     -- optional, 'gain'/'loss', part of the pairing
                               key if present
    repeat_index    int     -- optional, part of the pairing key if present
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional

import numpy as np
import pandas as pd
from statsmodels.stats.contingency_tables import mcnemar

from .common import (
    ClusteredLogitResult,
    LinearProbabilityResult,
    fit_clustered_logit_diff,
    fit_linear_probability_diff,
    require_columns,
)

REQUIRED_COLUMNS = ["scenario_id", "name_condition", "action"]
VALID_NAME_CONDITIONS = {"named", "anonymous"}
VALID_ACTIONS = {"buy", "sell", "hold"}

# Columns that, together with scenario_id, uniquely identify a matched
# pair (one named row + one anonymous row). Only the ones actually present
# in the input are used.
PAIR_KEY_CANDIDATES = ["scenario_id", "pnl_condition", "repeat_index", "agent_id"]


def validate_anonymization_data(df: pd.DataFrame) -> pd.DataFrame:
    require_columns(df, REQUIRED_COLUMNS, "anonymization input")
    out = df.copy()
    out["name_condition"] = out["name_condition"].str.lower()
    out["action"] = out["action"].str.lower()

    bad_name = set(out["name_condition"].unique()) - VALID_NAME_CONDITIONS
    if bad_name:
        raise ValueError(f"name_condition has invalid values: {bad_name}")
    bad_action = set(out["action"].unique()) - VALID_ACTIONS
    if bad_action:
        raise ValueError(f"action has invalid values: {bad_action}")
    if out.empty:
        raise ValueError("anonymization input has no rows")
    return out


def _pair_key_columns(df: pd.DataFrame) -> list[str]:
    cols = [c for c in PAIR_KEY_CANDIDATES if c in df.columns]
    if "scenario_id" not in cols:
        raise ValueError("scenario_id is required to establish the pairing key")
    return cols


def to_binary_outcome(df: pd.DataFrame, outcome: str) -> pd.Series:
    """Convert the categorical `action` column to a 0/1 indicator for the
    requested outcome ('buy' or 'sell'; 'hold' is always 0 for either).
    """
    if outcome not in ("buy", "sell"):
        raise ValueError("outcome must be 'buy' or 'sell'")
    return (df["action"] == outcome).astype(float)


@dataclass
class McNemarResult:
    outcome: str
    table: pd.DataFrame  # 2x2: rows=anonymous{0,1}, cols=named{0,1}
    statistic: float
    p_value: float
    n_pairs: int
    n_discordant: int
    exact: bool


def matched_pairs(df: pd.DataFrame, outcome: str) -> pd.DataFrame:
    """Reshape to one row per matched pair with columns
    [<pair keys>, named_<outcome>, anonymous_<outcome>].

    Raises if a pairing key maps to more than one row per name_condition
    (ambiguous pairing) -- that indicates the input isn't actually a
    clean paired design and the caller should resolve it upstream (e.g.
    by including repeat_index/agent_id in the key) rather than silently
    aggregating.
    """
    df = validate_anonymization_data(df)
    df = df.copy()
    df["_y"] = to_binary_outcome(df, outcome)

    key_cols = _pair_key_columns(df)
    dup = df.duplicated(subset=key_cols + ["name_condition"])
    if dup.any():
        raise ValueError(
            "pairing key is not unique per name_condition -- include more "
            "columns (e.g. repeat_index, agent_id) in the input, found "
            f"{int(dup.sum())} duplicate rows for key {key_cols}"
        )

    wide = df.pivot_table(
        index=key_cols, columns="name_condition", values="_y", aggfunc="first"
    )
    wide = wide.dropna(subset=["named", "anonymous"])
    if wide.empty:
        raise ValueError(
            "no complete matched pairs found: every scenario needs both a "
            "'named' and an 'anonymous' row sharing the same pairing key"
        )
    wide = wide.rename(columns={"named": f"named_{outcome}", "anonymous": f"anonymous_{outcome}"})
    return wide.reset_index()


def mcnemar_test(df: pd.DataFrame, outcome: str = "buy", exact: Optional[bool] = None) -> McNemarResult:
    """Paired test: does the named/anonymous condition change the binary
    `outcome` decision, for the same underlying scenario?

    `exact` controls whether the exact binomial McNemar test (recommended
    for small discordant-pair counts) or the chi-square approximation
    (with continuity correction) is used; if None, exact is used when the
    number of discordant pairs is small (<25), matching common practice.
    """
    pairs = matched_pairs(df, outcome)
    named_col, anon_col = f"named_{outcome}", f"anonymous_{outcome}"

    table = pd.crosstab(pairs[anon_col], pairs[named_col])
    for v in (0.0, 1.0):
        if v not in table.index:
            table.loc[v] = 0
        if v not in table.columns:
            table[v] = 0
    table = table.sort_index().sort_index(axis=1)
    table.index = ["anonymous=0", "anonymous=1"]
    table.columns = ["named=0", "named=1"]

    n_discordant = int(table.loc["anonymous=0", "named=1"] + table.loc["anonymous=1", "named=0"])
    use_exact = n_discordant < 25 if exact is None else exact

    res = mcnemar(table.values, exact=use_exact, correction=not use_exact)

    return McNemarResult(
        outcome=outcome,
        table=table,
        statistic=float(res.statistic),
        p_value=float(res.pvalue),
        n_pairs=len(pairs),
        n_discordant=n_discordant,
        exact=use_exact,
    )


@dataclass
class AnonymizationClusterResult:
    outcome: str
    lpm: LinearProbabilityResult
    logit: ClusteredLogitResult
    mcnemar: McNemarResult
    cluster_col: str


def cluster_robust_diff(
    df: pd.DataFrame,
    outcome: str = "buy",
    cluster_col: str = "scenario_id",
    alpha: float = 0.05,
) -> AnonymizationClusterResult:
    """Primary entry point: estimate the named-vs-anonymous effect on
    `outcome` with cluster-robust inference (clustered on `cluster_col`,
    default 'scenario_id' since repeats of the same scenario are
    correlated), plus the paired McNemar test as a complementary exact
    test on the matched pairs.
    """
    df = validate_anonymization_data(df)
    if cluster_col not in df.columns:
        raise ValueError(f"cluster_col '{cluster_col}' not found in input data")

    y = to_binary_outcome(df, outcome)
    treatment = (df["name_condition"] == "named").astype(float)
    cluster = df[cluster_col]

    lpm = fit_linear_probability_diff(y, treatment, cluster=cluster, alpha=alpha)
    logit = fit_clustered_logit_diff(y, treatment, cluster=cluster, alpha=alpha)
    mc = mcnemar_test(df, outcome=outcome)

    return AnonymizationClusterResult(
        outcome=outcome, lpm=lpm, logit=logit, mcnemar=mc, cluster_col=cluster_col
    )


def summarize(result: AnonymizationClusterResult) -> str:
    lpm = result.lpm
    return (
        f"Named-vs-anonymous effect on P({result.outcome}): "
        f"{lpm.coef:+.3f} [95% CI {lpm.ci_low:.3f}, {lpm.ci_high:.3f}] "
        f"(cluster-robust on '{result.cluster_col}', {lpm.n_clusters} clusters), "
        f"p={lpm.p_value:.4f}; McNemar p={result.mcnemar.p_value:.4f} "
        f"({result.mcnemar.n_discordant} discordant / {result.mcnemar.n_pairs} pairs)."
    )
