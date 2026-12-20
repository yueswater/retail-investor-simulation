"""
Unit tests for sinopac/bias/disposition.py, using synthetic data only.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import disposition  # noqa: E402


def make_strong_disposition_data(seed: int = 42, n_agents: int = 20, n_per_agent: int = 30) -> pd.DataFrame:
    """Synthetic dataset with a strong, known disposition effect:
    ~95% sell probability conditional on gain, ~5% conditional on loss,
    spread across many agents/clusters. Using near-1/near-0 (rather than
    exactly 1/0) avoids perfect separation in the logit fit.
    """
    rng = np.random.default_rng(seed)
    rows = []
    for agent_i in range(n_agents):
        agent_id = f"agent_{agent_i}"
        for i in range(n_per_agent):
            pnl_status = "gain" if i % 2 == 0 else "loss"
            if pnl_status == "gain":
                action = "sell" if rng.random() < 0.95 else "hold"
            else:
                action = "sell" if rng.random() < 0.05 else "hold"
            rows.append({
                "agent_id": agent_id,
                "date": f"2026-01-{(i % 28) + 1:02d}",
                "ticker": "2330",
                "position_pnl_status": pnl_status,
                "action": action,
            })
    return pd.DataFrame(rows)


def make_clustered_noise_data(
    seed: int = 7, n_agents: int = 20, n_repeats: int = 15, p_sell_gain: float = 0.6, p_sell_loss: float = 0.3
) -> pd.DataFrame:
    """Synthetic dataset illustrating exactly the failure mode the spec
    warns about: treating REPEATED CALLS to the same underlying decision
    as if they were independent market samples. For each agent, a single
    'would this agent sell on a gain' outcome and a single 'would this
    agent sell on a loss' outcome are drawn ONCE, then each is replicated
    `n_repeats` times (simulating re-querying the same agent/scenario
    repeatedly). The raw row count is large, but the true information
    content is only `n_agents` independent draws per condition -- a naive
    (non-clustered) standard error will badly understate uncertainty
    because it treats the `n_repeats` copies as independent evidence,
    while a cluster-robust SE (clustering on agent_id) correctly does not.
    """
    rng = np.random.default_rng(seed)
    rows = []
    for agent_i in range(n_agents):
        agent_id = f"agent_{agent_i}"
        sells_on_gain = rng.random() < p_sell_gain
        sells_on_loss = rng.random() < p_sell_loss
        for _ in range(n_repeats):
            rows.append({
                "agent_id": agent_id, "date": "2026-02-01", "ticker": "2330",
                "position_pnl_status": "gain", "action": "sell" if sells_on_gain else "hold",
            })
            rows.append({
                "agent_id": agent_id, "date": "2026-02-01", "ticker": "2330",
                "position_pnl_status": "loss", "action": "sell" if sells_on_loss else "hold",
            })
    return pd.DataFrame(rows)


def test_validate_disposition_data_rejects_bad_values():
    df = pd.DataFrame({
        "agent_id": ["a1"],
        "date": ["2026-01-01"],
        "ticker": ["2330"],
        "position_pnl_status": ["profit"],  # invalid
        "action": ["sell"],
    })
    with pytest.raises(ValueError):
        disposition.validate_disposition_data(df)


def test_proportions_known_answer_strong_effect():
    df = make_strong_disposition_data()
    summary = disposition.compute_proportions(df)
    assert summary.p_sell_gain > 0.85
    assert summary.p_sell_loss < 0.15
    # Known-answer check: the disposition effect should be large and close to 1.
    assert summary.diff > 0.7


def test_cluster_robust_diff_matches_proportions_point_estimate():
    df = make_strong_disposition_data()
    result = disposition.cluster_robust_diff(df, cluster_col="agent_id")
    # LPM coefficient on the gain indicator must exactly equal the
    # proportion difference (that's the whole point of a linear
    # probability model with a single binary regressor).
    assert result.lpm.coef == pytest.approx(result.proportions.diff, abs=1e-9)
    assert result.lpm.coef > 0.7
    assert result.lpm.p_value < 0.05
    assert result.lpm.n_clusters == df["agent_id"].nunique()


def test_cluster_robust_se_differs_from_naive_se():
    df = make_clustered_noise_data()

    clustered = disposition.cluster_robust_diff(df, cluster_col="agent_id")

    outcome = (df["action"] == "sell").astype(float)
    treatment = (df["position_pnl_status"] == "gain").astype(float)
    from sinopac.bias.common import fit_linear_probability_diff
    naive = fit_linear_probability_diff(outcome, treatment, cluster=None)

    # Same point estimate (OLS coefficient doesn't depend on the
    # covariance estimator)...
    assert clustered.lpm.coef == pytest.approx(naive.coef, abs=1e-9)
    # ...but materially different (larger) standard error once we respect
    # the strong intra-agent correlation in this synthetic dataset.
    assert clustered.lpm.se != pytest.approx(naive.se, rel=1e-3)
    assert clustered.lpm.se > naive.se


def test_default_cluster_col_prefers_cluster_id_over_agent_id():
    df = make_strong_disposition_data()
    # Need at least 2 distinct clusters for cluster-robust covariance to
    # be well-defined (statsmodels divides by n_groups - 1).
    df["cluster_id"] = np.where(np.arange(len(df)) % 2 == 0, "scenario_X", "scenario_Y")
    result = disposition.cluster_robust_diff(df)
    assert result.cluster_col == "cluster_id"


def test_missing_gain_or_loss_raises():
    df = make_strong_disposition_data()
    only_gain = df[df["position_pnl_status"] == "gain"]
    with pytest.raises(ValueError):
        disposition.compute_proportions(only_gain)


def test_naive_chi_square_runs_and_flags_as_supplementary():
    df = make_strong_disposition_data()
    chi = disposition.naive_chi_square_test(df)
    assert chi.p_value < 0.05
    assert "supplementary" in chi.warning.lower() or "diagnostic" in chi.warning.lower()


def test_summarize_produces_readable_string():
    df = make_strong_disposition_data()
    result = disposition.cluster_robust_diff(df)
    text = disposition.summarize(result)
    assert "disposition effect" in text
    assert "cluster-robust" in text
