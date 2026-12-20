import sys
from pathlib import Path

import numpy as np
import pandas as pd

from sinopac.bias import robustness_checks as rc  # noqa: E402


def test_period_of_leaves_june_out():
    assert rc.period_of(20251126) == "A"
    assert rc.period_of(20260529) == "A"
    assert rc.period_of(20260615) is None
    assert rc.period_of(20260701) == "B"


def test_alpha_recovers_planted_intercept():
    rng = np.random.default_rng(0)
    days = [int(d) for d in pd.bdate_range("2025-12-01", "2026-05-29").strftime("%Y%m%d")]
    m = rng.normal(0, 0.01, len(days))
    taiex = pd.Series(100 * np.cumprod(1 + m), index=days)
    r = 0.001 + 0.5 * np.r_[0.0, m[1:]]
    daily = pd.DataFrame({"day": days, "equity": 1e6 * np.cumprod(1 + r)})
    alpha = rc.agent_alpha(daily, taiex, "A")
    assert abs(alpha - 0.1 * (len(days) - 1)) < 1e-6
    assert np.isnan(rc.agent_alpha(daily, taiex, "B"))


def test_fut20_is_market_adjusted_and_stays_in_period():
    days = list(range(20260101, 20260131)) + list(range(20260201, 20260229))
    days = [d for d in days if rc.period_of(d) == "A"]
    taiex = pd.Series(np.linspace(100, 110, len(days)), index=days)
    stock = pd.Series(taiex.to_numpy() * 2, index=days)       # moves with the market
    orders = pd.DataFrame({"side": ["BUY", "BUY"], "trade_date": [days[0], days[-5]],
                           "ticker": ["X", "X"], "market": ["TWSE", "TWSE"]})
    v = rc.agent_fut20(orders, days, {("X", "TWSE"): stock}, taiex, "A")
    assert abs(v) < 1e-9                                     # only the first buy has a full window


def test_decision_signature_ignores_order_and_reasons():
    a = '{"orders":[{"action":"BUY","ticker":"2330","reason":"x"},{"action":"SELL","ticker":"2317"}]}'
    b = '{"orders":[{"action":"SELL","ticker":"2317","reason":"y"},{"action":"BUY","ticker":"2330"}],"hold_reason":""}'
    assert rc.decision_signature(a) == rc.decision_signature(b)
    assert rc.decision_signature('{"orders":[]}') != rc.decision_signature(a)
    assert rc.decision_signature("not json") == "unparsed"
