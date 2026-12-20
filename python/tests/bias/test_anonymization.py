"""
Unit tests for sinopac/bias/anonymization.py, using synthetic data only.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import anonymization  # noqa: E402


def make_paired_data(seed: int = 3, n_scenarios: int = 60, repeats: int = 3) -> pd.DataFrame:
    """Synthetic paired named/anonymous dataset with a known effect: named
    scenarios are much more likely to result in a 'buy' than the matched
    anonymous scenario (simulating a stock-name/halo effect).
    """
    rng = np.random.default_rng(seed)
    rows = []
    for s in range(1, n_scenarios + 1):
        for pnl in ("gain", "loss"):
            for r in range(1, repeats + 1):
                for name_condition, p_buy in (("named", 0.8), ("anonymous", 0.2)):
                    action = "buy" if rng.random() < p_buy else "hold"
                    rows.append({
                        "scenario_id": s,
                        "pnl_condition": pnl,
                        "repeat_index": r,
                        "name_condition": name_condition,
                        "action": action,
                    })
    return pd.DataFrame(rows)


def test_validate_rejects_bad_name_condition():
    df = pd.DataFrame({
        "scenario_id": [1],
        "name_condition": ["secret"],
        "action": ["buy"],
    })
    with pytest.raises(ValueError):
        anonymization.validate_anonymization_data(df)


def test_matched_pairs_detects_ambiguous_pairing_key():
    # Two 'named' rows for the same scenario_id with no repeat_index to
    # disambiguate -- must raise rather than silently aggregate.
    df = pd.DataFrame({
        "scenario_id": [1, 1, 1],
        "name_condition": ["named", "named", "anonymous"],
        "action": ["buy", "hold", "buy"],
    })
    with pytest.raises(ValueError):
        anonymization.matched_pairs(df, outcome="buy")


def test_mcnemar_known_effect_is_significant():
    df = make_paired_data()
    result = anonymization.mcnemar_test(df, outcome="buy")
    assert result.n_pairs > 0
    assert result.p_value < 0.01
    # more named=1/anonymous=0 discordant pairs than the reverse
    assert result.table.loc["anonymous=0", "named=1"] > result.table.loc["anonymous=1", "named=0"]


def test_cluster_robust_diff_recovers_known_effect_direction_and_significance():
    df = make_paired_data()
    result = anonymization.cluster_robust_diff(df, outcome="buy", cluster_col="scenario_id")
    assert result.lpm.coef > 0.3  # named increases P(buy) substantially
    assert result.lpm.p_value < 0.01
    assert result.lpm.n_clusters == df["scenario_id"].nunique()
    assert result.mcnemar.p_value < 0.01


def test_no_effect_data_gives_small_nonsignificant_diff():
    rng = np.random.default_rng(99)
    rows = []
    for s in range(1, 60 + 1):
        for name_condition in ("named", "anonymous"):
            action = "buy" if rng.random() < 0.5 else "hold"
            rows.append({"scenario_id": s, "name_condition": name_condition, "action": action})
    df = pd.DataFrame(rows)
    result = anonymization.cluster_robust_diff(df, outcome="buy", cluster_col="scenario_id")
    assert abs(result.lpm.coef) < 0.3


def test_summarize_mentions_mcnemar_and_cluster():
    df = make_paired_data()
    result = anonymization.cluster_robust_diff(df, outcome="buy", cluster_col="scenario_id")
    text = anonymization.summarize(result)
    assert "McNemar" in text
    assert "cluster-robust" in text
