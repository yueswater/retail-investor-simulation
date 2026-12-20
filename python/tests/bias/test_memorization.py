"""
Unit tests for sinopac/bias/memorization.py, using synthetic data only.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import memorization  # noqa: E402


def test_price_recall_error_perfect_recall_is_zero():
    predicted = pd.Series([100.0, 50.0, 25.0])
    true = pd.Series([100.0, 50.0, 25.0])
    err = memorization.price_recall_error(predicted, true)
    assert err.n == 3
    assert err.mean_abs_error == pytest.approx(0.0)
    assert err.rmse == pytest.approx(0.0)


def test_price_recall_error_known_offset():
    predicted = pd.Series([110.0, 55.0])
    true = pd.Series([100.0, 50.0])
    err = memorization.price_recall_error(predicted, true)
    assert err.mean_abs_error == pytest.approx(7.5)
    assert err.mean_relative_error == pytest.approx((10 / 100 + 5 / 50) / 2)


def test_price_recall_error_drops_nan_rows():
    predicted = pd.Series([100.0, np.nan, 25.0])
    true = pd.Series([100.0, 50.0, np.nan])
    err = memorization.price_recall_error(predicted, true)
    assert err.n == 1


def test_return_recall_error_basic():
    predicted = pd.Series([5.0, -2.0])
    true = pd.Series([3.0, -2.0])
    err = memorization.return_recall_error(predicted, true)
    assert err.n == 2
    assert err.mean_abs_error_pct == pytest.approx(1.0)


def test_direction_accuracy_known_answer():
    predicted = pd.Series(["up", "down", "flat", "up"])
    true = pd.Series(["up", "up", "flat", "down"])
    acc = memorization.direction_accuracy(predicted, true)
    assert acc.n == 4
    assert acc.n_correct == 2
    assert acc.accuracy == pytest.approx(0.5)
    assert acc.ci_low <= acc.accuracy <= acc.ci_high


def test_direction_accuracy_rejects_invalid_category():
    predicted = pd.Series(["sideways"])
    true = pd.Series(["up"])
    with pytest.raises(ValueError):
        memorization.direction_accuracy(predicted, true)


def test_abstention_rate_known_answer():
    abstained = pd.Series([True, True, False, False, False])
    rate = memorization.abstention_rate(abstained)
    assert rate.n == 5
    assert rate.n_abstained == 2
    assert rate.rate == pytest.approx(0.4)


def test_score_memory_probe_batch_integration():
    df = pd.DataFrame({
        "probe_id": ["p1", "p2", "p3", "p4"],
        "agent_id": ["a1", "a1", "a2", "a2"],
        "predicted_price": [100.0, np.nan, 200.0, 50.0],
        "true_price": [100.0, np.nan, 180.0, 55.0],
        "predicted_return_pct": [1.0, np.nan, 2.0, -1.0],
        "true_return_pct": [1.0, np.nan, 2.5, -1.5],
        "predicted_direction": ["up", pd.NA, "up", "down"],
        "true_direction": ["up", "down", "up", "up"],
        "abstained": [False, True, False, False],
    })
    summary = memorization.score_memory_probe_batch(df)
    assert summary.n_probes == 4
    assert summary.abstention.n_abstained == 1
    assert summary.abstention.rate == pytest.approx(0.25)
    # price/return errors should only be computed over the 3 non-abstained,
    # non-NaN rows (p1, p3, p4)
    assert summary.price_error.n == 3
    assert summary.return_error.n == 3
    # direction accuracy among answered: p1(up/up correct), p3(up/up correct),
    # p4(down/up incorrect) -> 2/3
    assert summary.direction_accuracy_answered.n == 3
    assert summary.direction_accuracy_answered.n_correct == 2
    # direction accuracy among all 4 rows (abstention counted as wrong) -> 2/4
    assert summary.direction_accuracy_all.n == 4
    assert summary.direction_accuracy_all.n_correct == 2


def test_score_memory_probe_batch_rejects_empty():
    with pytest.raises(ValueError):
        memorization.score_memory_probe_batch(pd.DataFrame())
