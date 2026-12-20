"""
Unit tests for sinopac/experiment/paired_experiment.py.

Uses a small synthetic securities table (NOT the real
data/normalized/securities.parquet) for most tests, so the tests don't
depend on the exact contents of the real data delivery. One test does
read the real config/experiments.yaml (read-only) to check the generator
honors the documented 80/2/2/3 = 960 design when no overrides are given.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import sys
from pathlib import Path

import pandas as pd
import pytest


from sinopac.experiment import paired_experiment as pe  # noqa: E402

PROJECT_ROOT = REPO_ROOT
EXPERIMENTS_CONFIG_PATH = PROJECT_ROOT / "config" / "experiments.yaml"
REAL_SECURITIES_PATH = PROJECT_ROOT / "data" / "normalized" / "securities.parquet"


def make_synthetic_securities(n: int = 200) -> pd.DataFrame:
    rows = []
    for i in range(n):
        rows.append({
            "market": "TWSE" if i % 2 == 0 else "TPEX",
            "ticker": f"{1000 + i}",
            "name": f"SyntheticCo{i}",
            "security_type": "ordinary_share",
            "listed_date": "2010-01-01",
            "delisted_date": None,
        })
    # a couple of ineligible rows: listed in the future, and delisted before as_of
    rows.append({
        "market": "TWSE", "ticker": "9991", "name": "TooNew",
        "security_type": "ordinary_share", "listed_date": "2099-01-01", "delisted_date": None,
    })
    rows.append({
        "market": "TWSE", "ticker": "9992", "name": "AlreadyGone",
        "security_type": "ordinary_share", "listed_date": "2005-01-01", "delisted_date": "2015-01-01",
    })
    rows.append({
        "market": "TWSE", "ticker": "9993", "name": "NotAStock",
        "security_type": "etf", "listed_date": "2005-01-01", "delisted_date": None,
    })
    return pd.DataFrame(rows)


def test_eligible_universe_excludes_future_listed_delisted_and_non_shares():
    securities = make_synthetic_securities(n=20)
    universe = pe.load_eligible_universe(securities, as_of_date="2026-01-01")
    tickers = set(universe["ticker"])
    assert "9991" not in tickers  # not listed yet as of as_of_date
    assert "9992" not in tickers  # already delisted
    assert "9993" not in tickers  # not an ordinary share
    assert "1000" in tickers


def test_select_scenario_tickers_is_reproducible_with_same_seed():
    securities = make_synthetic_securities(n=200)
    universe = pe.load_eligible_universe(securities, as_of_date="2026-01-01")
    a = pe.select_scenario_tickers(universe, n_scenarios=30, seed=123)
    b = pe.select_scenario_tickers(universe, n_scenarios=30, seed=123)
    pd.testing.assert_frame_equal(a, b)


def test_select_scenario_tickers_differs_with_different_seed():
    securities = make_synthetic_securities(n=200)
    universe = pe.load_eligible_universe(securities, as_of_date="2026-01-01")
    a = pe.select_scenario_tickers(universe, n_scenarios=30, seed=123)
    b = pe.select_scenario_tickers(universe, n_scenarios=30, seed=999)
    assert not a["ticker"].equals(b["ticker"])


def test_select_scenario_tickers_raises_if_universe_too_small():
    securities = make_synthetic_securities(n=5)
    universe = pe.load_eligible_universe(securities, as_of_date="2026-01-01")
    with pytest.raises(ValueError):
        pe.select_scenario_tickers(universe, n_scenarios=30, seed=1)


def test_generate_matrix_shape_and_columns():
    securities = make_synthetic_securities(n=200)
    matrix = pe.generate_paired_experiment_matrix(
        securities,
        as_of_date="2026-01-01",
        seed=42,
        n_scenarios=10,
        pnl_conditions=("gain", "loss"),
        name_conditions=("named", "anonymous"),
        repeats=3,
    )
    assert len(matrix) == 10 * 2 * 2 * 3
    expected_cols = {
        "row_uid", "scenario_id", "market", "ticker", "pnl_condition",
        "name_condition", "repeat_index", "as_of_date", "seed",
    }
    assert expected_cols.issubset(matrix.columns)
    assert matrix["scenario_id"].nunique() == 10
    assert set(matrix["pnl_condition"].unique()) == {"gain", "loss"}
    assert set(matrix["name_condition"].unique()) == {"named", "anonymous"}
    assert matrix["row_uid"].is_unique
    assert (matrix["seed"] == 42).all()


def test_generate_matrix_is_fully_reproducible_with_same_seed():
    securities = make_synthetic_securities(n=200)
    kwargs = dict(as_of_date="2026-01-01", seed=777, n_scenarios=15,
                  pnl_conditions=("gain", "loss"), name_conditions=("named", "anonymous"),
                  repeats=2)
    m1 = pe.generate_paired_experiment_matrix(securities, **kwargs)
    m2 = pe.generate_paired_experiment_matrix(securities, **kwargs)
    pd.testing.assert_frame_equal(m1, m2)


def test_generate_matrix_uses_config_defaults_when_not_overridden():
    securities = make_synthetic_securities(n=200)
    cfg = pe.load_paired_experiment_config(EXPERIMENTS_CONFIG_PATH)
    matrix = pe.generate_paired_experiment_matrix(
        securities, as_of_date="2026-01-01", seed=1, config_path=EXPERIMENTS_CONFIG_PATH
    )
    assert matrix["scenario_id"].nunique() == cfg.n_scenarios
    assert len(matrix) == (
        cfg.n_scenarios * len(cfg.pnl_conditions) * len(cfg.name_conditions) * cfg.repeats
    )
    # Documented design: 80 * 2 * 2 * 3 = 960
    assert len(matrix) == 960


def test_save_and_reload_matrix_parquet(tmp_path):
    securities = make_synthetic_securities(n=200)
    matrix = pe.generate_paired_experiment_matrix(
        securities, as_of_date="2026-01-01", seed=5, n_scenarios=5,
        pnl_conditions=("gain", "loss"), name_conditions=("named", "anonymous"), repeats=2,
    )
    out_path = tmp_path / "matrix.parquet"
    pe.save_experiment_matrix(matrix, out_path)
    reloaded = pd.read_parquet(out_path)
    pd.testing.assert_frame_equal(matrix, reloaded)


@pytest.mark.skipif(not REAL_SECURITIES_PATH.exists(), reason="real securities data not available")
def test_generate_matrix_against_real_securities_table_no_future_peeking():
    """Sanity check against the real data/normalized/securities.parquet:
    every selected ticker must already have been listed, and not yet
    delisted, as of the chosen as_of_date -- i.e. selection never uses
    information that would only be known after as_of_date.
    """
    securities = pd.read_parquet(REAL_SECURITIES_PATH)
    as_of_date = "2025-11-26"  # backtest_start per config/market.yaml
    matrix = pe.generate_paired_experiment_matrix(
        securities, as_of_date=as_of_date, seed=1, n_scenarios=20,
        pnl_conditions=("gain", "loss"), name_conditions=("named", "anonymous"), repeats=1,
    )
    chosen = securities.merge(
        matrix[["ticker", "market"]].drop_duplicates(), on=["market", "ticker"], how="inner"
    )
    listed = pd.to_datetime(chosen["listed_date"])
    delisted = pd.to_datetime(chosen["delisted_date"])
    as_of = pd.Timestamp(as_of_date)
    assert (listed <= as_of).all()
    assert (delisted.isna() | (delisted > as_of)).all()
