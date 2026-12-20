import unittest

import numpy as np
from sinopac.cash.ewma_cash import lower_rank, redeem, replay, sale, signals
from sinopac.cash.idle_cash import UNIT

from .sample_book import sample_book


class TestOverlay(unittest.TestCase):
    def test_prefix(self):
        cash = np.array([[100, 100], [50, 120], [60, 70], [30, 200], [10000, 1]]) * UNIT
        short = signals(cash[:-1], [0.05])
        long = signals(cash, [0.05])
        for i in range(2, 5):
            np.testing.assert_array_equal(short[i], long[i][:-1])
        a, _ = lower_rank(cash[:-1], short[3], short[4], 0.5)
        b, _ = lower_rank(cash, long[3], long[4], 0.5)
        np.testing.assert_array_equal(a, b[:-1])
        assert np.all(b <= cash)

    def test_sell(self):
        p = 100 * UNIT
        q = np.array([0, 1, 1000, 2000])
        net, fee, tax = sale(q, p)
        np.testing.assert_array_equal(fee / UNIT, [0, 1, 143, 285])
        np.testing.assert_array_equal(tax / UNIT, [0, 0, 100, 200])
        np.testing.assert_array_equal(redeem(q, p, net), q)
        np.testing.assert_array_equal(redeem(q, p, net + 1), q)

    def test_reconcile(self):
        b = sample_book()
        base, _ = replay(b, np.zeros_like(b.cash), "zero")
        assert (base.extra_gain == 0).all() and (base.fees == 0).all()
        a, d = replay(b, b.cash // 2, "test")
        flow = (d.sell - d.buy) * d.price + d.dividend_paid - d.fee - d.tax
        change = (
            flow.groupby(d.account).sum()
            + a.set_index("account").index.map(d.groupby("account").shares.last())
            * b.close[-1]
            / UNIT
        )
        np.testing.assert_allclose(change, a.extra_gain, atol=0.0001)
        np.testing.assert_allclose(
            a.extra_after_exit, a.extra_gain - a.exit_fee - a.exit_tax
        )
