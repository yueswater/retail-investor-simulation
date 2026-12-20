"""
paired_experiment.py
======================

Generator for the paired named/anonymous x gain/loss experiment matrix
described in config/experiments.yaml (`paired_experiment`):

    80 scenarios x 2 pnl_conditions x 2 name_conditions x 3 repeats = 960 rows

This module only produces the *list of experiment cells to run* -- one
row per (scenario, pnl_condition, name_condition, repeat). It does not
call any model and does not run any backtest; the output is meant to be
handed to the Phase 5 backtest engine / Phase 4 agent_runner, which will
execute each row and log the result via sql/experiment_log_schema.sql.

Reproducibility
-----------------
Scenario-ticker selection is randomized (there is no principled reason to
prefer one ticker over another a priori), so it must be done with a
caller-supplied, fixed `seed` using `numpy.random.default_rng` (NOT the
global `random` module and NOT an unseeded generator) -- the exact same
seed + inputs always produces the exact same matrix. The seed is also
written into the output as a column, so any generated matrix is
self-documenting about how it was produced.

No future-information leakage in scenario selection
------------------------------------------------------
The only thing this module uses to decide which tickers are even
*eligible* to be sampled for a scenario is whether the ticker was already
listed (and not yet delisted) as of `as_of_date`, per the `listed_date` /
`delisted_date` columns of data/normalized/securities.parquet. Those are
fixed historical facts about *existence*, not performance -- using them
is not "peeking at the future". This module deliberately never looks at
data/normalized/daily_prices.parquet (or any other price/return/outcome
table) when selecting scenarios, so scenarios cannot be cherry-picked by
how a ticker's price actually moved after `as_of_date`.
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

from dataclasses import dataclass
from pathlib import Path
from typing import Optional, Sequence

import numpy as np
import pandas as pd
import yaml

PROJECT_ROOT = REPO_ROOT
DEFAULT_EXPERIMENTS_CONFIG_PATH = PROJECT_ROOT / "config" / "experiments.yaml"
DEFAULT_SECURITIES_PATH = PROJECT_ROOT / "data" / "normalized" / "securities.parquet"


@dataclass
class PairedExperimentConfig:
    n_scenarios: int
    pnl_conditions: tuple[str, ...]
    name_conditions: tuple[str, ...]
    repeats: int


def load_paired_experiment_config(config_path: Optional[Path] = None) -> PairedExperimentConfig:
    """Read-only load of the `paired_experiment` block from
    config/experiments.yaml. This module never writes to config/.
    """
    path = Path(config_path) if config_path is not None else DEFAULT_EXPERIMENTS_CONFIG_PATH
    with open(path, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    pe = cfg["paired_experiment"]
    return PairedExperimentConfig(
        n_scenarios=int(pe["scenarios"]),
        pnl_conditions=tuple(pe["pnl_conditions"]),
        name_conditions=tuple(pe["name_conditions"]),
        repeats=int(pe["repeats"]),
    )


def load_eligible_universe(securities_df: pd.DataFrame, as_of_date: str) -> pd.DataFrame:
    """Return the subset of `securities_df` that was tradable as of
    `as_of_date`: an ordinary share, already listed, and not yet
    delisted. Uses only `listed_date`/`delisted_date` (known facts about
    existence as of any later date) -- never price history.
    """
    as_of = pd.Timestamp(as_of_date)
    df = securities_df.copy()

    listed = pd.to_datetime(df["listed_date"])
    delisted = pd.to_datetime(df["delisted_date"])

    eligible = (
        (df["security_type"] == "ordinary_share")
        & (listed <= as_of)
        & (delisted.isna() | (delisted > as_of))
    )
    out = df.loc[eligible, ["market", "ticker", "name"]].drop_duplicates(subset=["market", "ticker"])
    return out.sort_values(["market", "ticker"]).reset_index(drop=True)


def select_scenario_tickers(universe: pd.DataFrame, n_scenarios: int, seed: int) -> pd.DataFrame:
    """Deterministically (given `seed`) sample `n_scenarios` distinct
    tickers from `universe` using a seeded Generator -- NOT the global
    `random` module or an unseeded `numpy.random` call, so that re-running
    with the same seed and the same universe always yields the same
    scenario-ticker assignment.
    """
    if n_scenarios > len(universe):
        raise ValueError(
            f"requested {n_scenarios} scenarios but only {len(universe)} eligible "
            "tickers are available as of as_of_date"
        )
    rng = np.random.default_rng(seed)
    # universe is already sorted deterministically, so positional indices
    # chosen by the seeded rng map to a reproducible set of rows.
    idx = rng.choice(len(universe), size=n_scenarios, replace=False)
    idx = np.sort(idx)  # deterministic row order independent of rng internals
    chosen = universe.iloc[idx].reset_index(drop=True)
    chosen.insert(0, "scenario_id", np.arange(1, n_scenarios + 1))
    return chosen


def generate_paired_experiment_matrix(
    securities_df: pd.DataFrame,
    as_of_date: str,
    seed: int,
    n_scenarios: Optional[int] = None,
    pnl_conditions: Optional[Sequence[str]] = None,
    name_conditions: Optional[Sequence[str]] = None,
    repeats: Optional[int] = None,
    config_path: Optional[Path] = None,
) -> pd.DataFrame:
    """Build the full paired experiment matrix.

    Any of n_scenarios/pnl_conditions/name_conditions/repeats left as
    None is read from config/experiments.yaml's `paired_experiment` block.

    Returns a DataFrame with one row per experiment cell, columns:
        scenario_id, market, ticker, pnl_condition, name_condition,
        repeat_index, as_of_date, seed, row_uid

    `row_uid` is a stable integer 0..N-1 assigned by the deterministic
    sort order below (scenario_id, pnl_condition, name_condition,
    repeat_index), so it is reproducible across runs with the same
    inputs/seed -- it is NOT a random id.
    """
    cfg = load_paired_experiment_config(config_path)
    n_scenarios = cfg.n_scenarios if n_scenarios is None else n_scenarios
    pnl_conditions = tuple(cfg.pnl_conditions) if pnl_conditions is None else tuple(pnl_conditions)
    name_conditions = tuple(cfg.name_conditions) if name_conditions is None else tuple(name_conditions)
    repeats = cfg.repeats if repeats is None else repeats

    universe = load_eligible_universe(securities_df, as_of_date)
    scenarios = select_scenario_tickers(universe, n_scenarios, seed)

    rows = []
    for _, srow in scenarios.iterrows():
        for pnl in pnl_conditions:
            for name_cond in name_conditions:
                for repeat_index in range(1, repeats + 1):
                    rows.append({
                        "scenario_id": int(srow["scenario_id"]),
                        "market": srow["market"],
                        "ticker": srow["ticker"],
                        "pnl_condition": pnl,
                        "name_condition": name_cond,
                        "repeat_index": repeat_index,
                        "as_of_date": str(as_of_date),
                        "seed": int(seed),
                    })

    matrix = pd.DataFrame(rows)
    matrix = matrix.sort_values(
        ["scenario_id", "pnl_condition", "name_condition", "repeat_index"]
    ).reset_index(drop=True)
    matrix.insert(0, "row_uid", np.arange(len(matrix)))
    return matrix


def save_experiment_matrix(matrix: pd.DataFrame, out_path: Path) -> None:
    """Write the generated matrix to Parquet (preferred) or CSV, inferred
    from `out_path`'s suffix.
    """
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.suffix == ".parquet":
        matrix.to_parquet(out_path, index=False)
    elif out_path.suffix == ".csv":
        matrix.to_csv(out_path, index=False)
    else:
        raise ValueError("out_path must end in .parquet or .csv")


def main() -> None:  # pragma: no cover - thin CLI wrapper
    import argparse

    parser = argparse.ArgumentParser(description="Generate the paired experiment matrix.")
    parser.add_argument("--as-of-date", required=True, help="Decision-time cutoff, e.g. 2025-11-26")
    parser.add_argument("--seed", required=True, type=int, help="Fixed RNG seed (required, no default)")
    parser.add_argument("--securities-path", default=str(DEFAULT_SECURITIES_PATH))
    parser.add_argument("--config-path", default=str(DEFAULT_EXPERIMENTS_CONFIG_PATH))
    parser.add_argument("--out", required=True, help="Output path, .parquet or .csv")
    args = parser.parse_args()

    securities_df = pd.read_parquet(args.securities_path)
    matrix = generate_paired_experiment_matrix(
        securities_df, args.as_of_date, args.seed, config_path=args.config_path
    )
    save_experiment_matrix(matrix, Path(args.out))
    print(f"wrote {len(matrix)} rows to {args.out} (seed={args.seed})")


if __name__ == "__main__":  # pragma: no cover
    main()
