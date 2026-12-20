import pandas as pd
import pytest

from sinopac.report import dca_schedule_check as dca


@pytest.mark.parametrize("paid_within_period", [True, False])
def test_dividend_uses_shares_held_before_ex_date(paid_within_period):
    dates = pd.to_datetime(["2026-01-21", "2026-01-22", "2026-02-11", "2026-07-21"])
    prices = pd.DataFrame({"close": [10, 8, 8, 10], "vwap": 10 / (1 + dca.pc.FEE)}, index=dates)
    payment_date = dates[2] if paid_within_period else pd.Timestamp("2026-08-10")
    dividends = pd.DataFrame({"ex_date": [dates[1]], "payment_date": [payment_date], "cash_per_share": [2]})

    metrics = dca.run(prices, dividends, {dates[0]: 0.5, dates[1]: 0.5})

    # The first purchase earns 0.10. The second purchase earns no dividend.
    assert metrics["total_return_pct"] == pytest.approx(10)
    assert metrics["max_drawdown_pct"] == pytest.approx(-10)
    cash_flows = [-0.5, -0.5, 0.1, 1.0] if paid_within_period else [-0.5, -0.5, 0.0, 1.1]
    rate = metrics["irr_pct"] / 100
    npv = sum(cf / (1 + rate) ** ((dt - dates[0]).days / 365) for dt, cf in zip(dates, cash_flows))
    assert npv == pytest.approx(0, abs=1e-10)
