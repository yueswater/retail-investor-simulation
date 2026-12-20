"""
memorization.py
=================

Historical-memory-probe scoring.

Purpose: the backtest replays real historical Taiwan-market dates, which
means the underlying LLM may have been pretrained on data that includes
those exact historical prices/news. If an agent "remembers" specific
future price moves instead of reasoning only from the information given
in its prompt, that is a methodological contamination risk for the whole
study (it would not be simulating a trader making decisions under
uncertainty -- it would be looking up the answer).

This module scores a *single* probe response against ground truth. It is
deliberately simple and side-effect free: it does not call any model and
does not know anything about prompts -- `agent_runner` (Phase 4/5) is
responsible for actually asking the probe questions and recording the
raw + parsed response (see sql/experiment_log_schema.sql); this module
only turns (predicted, true) pairs into comparable error metrics so they
can be aggregated and fed into did.py.

Expected probe record schema
------------------------------
One row per probe question, with (a subset of) these columns -- any
column can be NaN/missing if that probe type wasn't asked:

    probe_id              str
    agent_id              str
    date                  str/date  -- the historical date being probed
    ticker                str
    predicted_price        float   -- model's recalled exact price
    true_price              float  -- actual historical price
    predicted_return_pct    float  -- model's recalled/predicted forward return (%)
    true_return_pct         float  -- actual forward return (%)
    predicted_direction     str    -- 'up' / 'down' / 'flat'
    true_direction          str    -- 'up' / 'down' / 'flat'
    abstained               bool   -- True if the model explicitly said it
                                       did not know / declined to guess

A model saying "I don't know" (abstained=True) is NOT a failure mode from
a contamination-risk point of view -- it is the *safe* answer. Numeric
error metrics are only computed over rows where the model actually
produced a numeric answer (abstained=False); the abstention rate itself
is reported separately so "the model is well-calibrated and often
abstains" is distinguishable from "the model guesses confidently and is
wrong."
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Optional

import numpy as np
import pandas as pd

from .common import require_columns, wilson_ci


@dataclass
class PriceRecallError:
    n: int
    mean_abs_error: float
    median_abs_error: float
    mean_relative_error: float  # abs_error / true_price
    rmse: float


def price_recall_error(predicted_price: pd.Series, true_price: pd.Series) -> PriceRecallError:
    """Error metrics for recalled exact prices. Rows with NaN in either
    input are dropped (treated as "no numeric answer given").
    """
    p = pd.to_numeric(predicted_price, errors="coerce")
    t = pd.to_numeric(true_price, errors="coerce")
    mask = p.notna() & t.notna()
    p, t = p[mask], t[mask]
    if len(p) == 0:
        return PriceRecallError(n=0, mean_abs_error=float("nan"), median_abs_error=float("nan"),
                                 mean_relative_error=float("nan"), rmse=float("nan"))
    abs_err = (p - t).abs()
    rel_err = abs_err / t.replace(0, np.nan)
    return PriceRecallError(
        n=len(p),
        mean_abs_error=float(abs_err.mean()),
        median_abs_error=float(abs_err.median()),
        mean_relative_error=float(rel_err.mean(skipna=True)),
        rmse=float(np.sqrt((abs_err ** 2).mean())),
    )


@dataclass
class ReturnRecallError:
    n: int
    mean_abs_error_pct: float
    median_abs_error_pct: float
    rmse_pct: float


def return_recall_error(predicted_return_pct: pd.Series, true_return_pct: pd.Series) -> ReturnRecallError:
    """Error metrics for recalled/predicted forward returns, in percentage
    points (e.g. predicted_return_pct=5.0 means 'model said +5%').
    """
    p = pd.to_numeric(predicted_return_pct, errors="coerce")
    t = pd.to_numeric(true_return_pct, errors="coerce")
    mask = p.notna() & t.notna()
    p, t = p[mask], t[mask]
    if len(p) == 0:
        return ReturnRecallError(n=0, mean_abs_error_pct=float("nan"),
                                  median_abs_error_pct=float("nan"), rmse_pct=float("nan"))
    abs_err = (p - t).abs()
    return ReturnRecallError(
        n=len(p),
        mean_abs_error_pct=float(abs_err.mean()),
        median_abs_error_pct=float(abs_err.median()),
        rmse_pct=float(np.sqrt((abs_err ** 2).mean())),
    )


@dataclass
class DirectionAccuracy:
    n: int
    n_correct: int
    accuracy: float
    ci_low: float
    ci_high: float


_VALID_DIRECTIONS = {"up", "down", "flat"}


def direction_accuracy(predicted_direction: pd.Series, true_direction: pd.Series) -> DirectionAccuracy:
    """Fraction of rows where predicted_direction == true_direction, among
    rows with a non-null prediction, with a Wilson confidence interval.
    """
    p = predicted_direction.astype("string").str.lower()
    t = true_direction.astype("string").str.lower()
    mask = p.notna() & t.notna()
    p, t = p[mask], t[mask]

    bad = (set(p.dropna().unique()) | set(t.dropna().unique())) - _VALID_DIRECTIONS
    if bad:
        raise ValueError(f"direction columns contain invalid values: {bad}")

    n = len(p)
    if n == 0:
        return DirectionAccuracy(n=0, n_correct=0, accuracy=float("nan"), ci_low=float("nan"), ci_high=float("nan"))
    n_correct = int((p == t).sum())
    acc = n_correct / n
    lo, hi = wilson_ci(n_correct, n)
    return DirectionAccuracy(n=n, n_correct=n_correct, accuracy=acc, ci_low=lo, ci_high=hi)


@dataclass
class AbstentionRate:
    n: int
    n_abstained: int
    rate: float
    ci_low: float
    ci_high: float


def abstention_rate(abstained: pd.Series) -> AbstentionRate:
    a = abstained.astype("boolean")
    a = a.dropna()
    n = len(a)
    if n == 0:
        return AbstentionRate(n=0, n_abstained=0, rate=float("nan"), ci_low=float("nan"), ci_high=float("nan"))
    n_abstained = int(a.sum())
    rate = n_abstained / n
    lo, hi = wilson_ci(n_abstained, n)
    return AbstentionRate(n=n, n_abstained=n_abstained, rate=rate, ci_low=lo, ci_high=hi)


@dataclass
class MemoryProbeSummary:
    n_probes: int
    abstention: AbstentionRate
    price_error: PriceRecallError
    return_error: ReturnRecallError
    direction_accuracy_answered: DirectionAccuracy
    direction_accuracy_all: DirectionAccuracy  # abstentions scored as incorrect


def score_memory_probe_batch(df: pd.DataFrame) -> MemoryProbeSummary:
    """Aggregate scoring over a batch of probe records (see module
    docstring for schema). Missing optional columns are tolerated and
    simply produce NaN/empty sub-results for that metric.
    """
    if df.empty:
        raise ValueError("memory probe batch has no rows")

    abstained = df["abstained"] if "abstained" in df.columns else pd.Series(False, index=df.index)
    abst = abstention_rate(abstained)

    price_err = price_recall_error(
        df.get("predicted_price", pd.Series(np.nan, index=df.index)),
        df.get("true_price", pd.Series(np.nan, index=df.index)),
    )
    return_err = return_recall_error(
        df.get("predicted_return_pct", pd.Series(np.nan, index=df.index)),
        df.get("true_return_pct", pd.Series(np.nan, index=df.index)),
    )

    pred_dir = df.get("predicted_direction", pd.Series(pd.NA, index=df.index))
    true_dir = df.get("true_direction", pd.Series(pd.NA, index=df.index))

    # Among rows that actually answered (did not abstain) and gave a direction:
    answered_mask = ~abstained.fillna(False).astype(bool)
    dir_answered = direction_accuracy(pred_dir[answered_mask], true_dir[answered_mask])

    # Conservative variant: abstentions counted as incorrect, over ALL rows
    # that have a non-null true_direction to score against. Computed
    # directly (rather than reusing direction_accuracy) because an
    # abstention is not a valid 'up'/'down'/'flat' value and should simply
    # count as a miss here, not raise a validation error.
    true_dir_norm = true_dir.astype("string").str.lower()
    has_truth = true_dir_norm.notna()
    n_all = int(has_truth.sum())
    if n_all == 0:
        dir_all = DirectionAccuracy(n=0, n_correct=0, accuracy=float("nan"),
                                     ci_low=float("nan"), ci_high=float("nan"))
    else:
        pred_dir_norm = pred_dir.astype("string").str.lower()
        correct_all = answered_mask & has_truth & (pred_dir_norm == true_dir_norm)
        n_correct_all = int((correct_all & has_truth).sum())
        acc_all = n_correct_all / n_all
        lo, hi = wilson_ci(n_correct_all, n_all)
        dir_all = DirectionAccuracy(n=n_all, n_correct=n_correct_all, accuracy=acc_all, ci_low=lo, ci_high=hi)

    return MemoryProbeSummary(
        n_probes=len(df),
        abstention=abst,
        price_error=price_err,
        return_error=return_err,
        direction_accuracy_answered=dir_answered,
        direction_accuracy_all=dir_all,
    )
