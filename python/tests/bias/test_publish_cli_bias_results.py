from pathlib import Path
from types import SimpleNamespace
import sys

import numpy as np
import pandas as pd
import pytest

from sinopac.bias import publish_cli_bias_results as pub


def fixture():
    row = {c: 0.0 for c in pub.MEASURES}
    row.update(agent_id="neutral-01", group="neutral", agent_number=1,
               initial_capital_twd=100, final_equity_twd=110, add_rate_loss=np.nan)
    old = pd.DataFrame(dict(day=[20260101, 20260102], cash=[500000, 500000],
                            stock_value=[500000, 500000], n_holdings=[1, 1], receivable=[100000, 100000]))
    card = SimpleNamespace(agents=pd.DataFrame([row]), results={"neutral-01": SimpleNamespace(daily=old)})
    daily = pd.DataFrame(dict(agent_id=["neutral-01"] * 2, date=["2026-01-01", "2026-01-02"],
                              cash_twd=[50, 50], holdings_value_twd=[50, 50], n_positions=[1, 1],
                              initial_capital_twd=[100, 100], receivable_twd=[5, 10],
                              account_value_twd=[105, 110], buy_amount_twd=[50, 0], sell_amount_twd=[0, 0]))
    return card, daily


def test_uses_visible_receivable_and_keeps_undefined_rate():
    card, daily = fixture()
    a, corrections = pub.curated_agents(card, daily)
    assert a.mean_stock_share.iloc[0] == pytest.approx((50 / 105 + 50 / 110) / 2)
    assert a.turnover_annual_oneway.iloc[0] == pytest.approx(25 / 107.5 * 365.25)
    assert np.isnan(a.add_loss_minus_gain.iloc[0])
    assert corrections[0]["changed_days"] == 1
    assert corrections[0]["max_abs_receivable_difference_twd"] == 5


def test_rejects_mismatched_book_and_duplicate_dates():
    card, daily = fixture()
    with pytest.raises(ValueError, match="duplicate"):
        pub.curated_agents(card, pd.concat([daily, daily]))
    daily.loc[0, "cash_twd"] += 1
    with pytest.raises(ValueError, match="replay mismatch"):
        pub.curated_agents(card, daily)
