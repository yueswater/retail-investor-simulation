"""
Unit tests for sinopac/bias/did.py, using synthetic data only.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import did  # noqa: E402

PROJECT_ROOT = REPO_ROOT
MARKET_CONFIG_PATH = PROJECT_ROOT / "config" / "market.yaml"


def make_did_data(
    seed: int = 11,
    n_scenarios: int = 60,
    repeats: int = 5,
    p_named_a: float = 0.7,
    p_anon_a: float = 0.2,
    p_named_b: float = 0.3,
    p_anon_b: float = 0.2,
) -> pd.DataFrame:
    """Synthetic dataset with a KNOWN DiD effect:
        Named_A - Anon_A = p_named_a - p_anon_a = 0.5
        Named_B - Anon_B = p_named_b - p_anon_b = 0.1
        DiD = 0.5 - 0.1 = 0.4
    Clustered on scenario_id (repeats within a scenario share nothing else,
    but are still the clustering unit the real experimental design uses).
    """
    rng = np.random.default_rng(seed)
    rows = []
    probs = {
        ("period_a", "named"): p_named_a,
        ("period_a", "anonymous"): p_anon_a,
        ("period_b", "named"): p_named_b,
        ("period_b", "anonymous"): p_anon_b,
    }
    for s in range(1, n_scenarios + 1):
        for period in ("period_a", "period_b"):
            for name_condition in ("named", "anonymous"):
                p = probs[(period, name_condition)]
                for _ in range(repeats):
                    outcome = 1.0 if rng.random() < p else 0.0
                    rows.append({
                        "scenario_id": s,
                        "period": period,
                        "name_condition": name_condition,
                        "outcome": outcome,
                    })
    return pd.DataFrame(rows)


def test_load_memory_probe_periods_matches_config():
    periods = did.load_memory_probe_periods(MARKET_CONFIG_PATH)
    assert periods["period_a"]["start"] == pd.Timestamp("2025-11-26")
    assert periods["period_a"]["end"] == pd.Timestamp("2026-05-31")
    assert periods["buffer"]["start"] == pd.Timestamp("2026-06-01")
    assert periods["period_b"]["end"] == pd.Timestamp("2026-11-26")


def test_classify_period():
    periods = did.load_memory_probe_periods(MARKET_CONFIG_PATH)
    assert did.classify_period("2026-01-15", periods) == "period_a"
    assert did.classify_period("2026-06-15", periods) == "buffer"
    assert did.classify_period("2026-08-01", periods) == "period_b"
    assert did.classify_period("2020-01-01", periods) == "other"


def test_validate_rejects_buffer_period():
    df = pd.DataFrame({
        "period": ["buffer"],
        "name_condition": ["named"],
        "outcome": [1.0],
    })
    with pytest.raises(ValueError):
        did.validate_did_data(df)


def test_did_regression_recovers_known_interaction_effect():
    df = make_did_data()
    result = did.did_regression(df, cluster_col="scenario_id")
    # Known DiD = 0.4, allow statistical slack given finite synthetic n.
    assert result.did_estimate == pytest.approx(0.4, abs=0.08)
    assert result.did_estimate_p_value < 0.05
    assert result.n_clusters == df["scenario_id"].nunique()
    # Named effect should be large in period_a and small in period_b.
    assert result.named_effect_period_a == pytest.approx(0.5, abs=0.1)
    assert result.named_effect_period_b == pytest.approx(0.1, abs=0.1)


def test_did_regression_no_interaction_gives_near_zero_did():
    # Same named-vs-anon gap in both periods -> DiD should be ~0.
    df = make_did_data(p_named_a=0.6, p_anon_a=0.2, p_named_b=0.6, p_anon_b=0.2, seed=55)
    result = did.did_regression(df, cluster_col="scenario_id")
    assert abs(result.did_estimate) < 0.1


def test_warning_is_present_in_result_and_summary():
    df = make_did_data()
    result = did.did_regression(df, cluster_col="scenario_id")
    assert "NOT a causally identified estimate" in result.warning
    assert result.warning == did.DID_INTERPRETATION_WARNING
    text = did.summarize(result)
    assert "WARNING" in text
    assert "NOT a causally identified estimate" in text


def test_did_regression_defaults_cluster_to_scenario_id():
    df = make_did_data()
    result = did.did_regression(df)  # no explicit cluster_col
    assert result.cluster_col == "scenario_id"
