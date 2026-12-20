import unittest

import numpy as np
import pandas as pd
from sinopac.cash.threshold_cash import DEST, UNIT, Engine, fractions, replay, targets

from .sample_book import sample_book


class ThresholdTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.b = sample_book()

    def test_engine_matches_python(self):
        b = self.b
        params = np.array([[0, 1], [1, 1], [0.34, 0.51], [0.996, 0.4]])
        table, trace = Engine(b).run(params, trace=True)
        for i, (theta, alpha) in enumerate(params):
            a, _ = replay(b, targets(b, theta, alpha), "check")
            for col in ["extra_gain", "extra_after_exit", "fees", "purchase_cost"]:
                self.assertAlmostEqual(a[col].sum(), table.iloc[i][col], places=4)
            self.assertAlmostEqual(
                a.extra_after_exit.sum(), trace[i, -1, 0] / UNIT, places=4
            )
            self.assertEqual((a.pre_sale_gap > 0).sum(), trace[i, -1, 1])
            self.assertEqual((a.gap > 0).sum(), trace[i, -1, 2])
            self.assertAlmostEqual(a.mdd.mean(), table.iloc[i].mdd)

    def test_no_future_fraction(self):
        c = self.b.cash
        for smooth in [True, False]:
            short = fractions(c[:115], c[:115] // 2, 0.05, smooth)
            full = fractions(c, c // 2, 0.05, smooth)
            np.testing.assert_equal(full[:115], short)
            assert np.all((full >= 0) & (full <= 1))

    def test_threshold(self):
        b = self.b
        np.testing.assert_equal(targets(b, 1.0, 1.0), 0)
        np.testing.assert_equal(targets(b, 0.0, 1.0), b.cash)
        self.assertAlmostEqual(
            targets(b, 0.3, 0.8)[0, 0] / UNIT, 0.56 * b.initial[0] / UNIT, places=3
        )

    def test_oracle(self):
        b = self.b
        budget = np.zeros_like(b.cash)
        budget[0] = b.cash.min(axis=0)
        a, _ = replay(b, budget, "oracle", False)
        assert not a.gap.any()

    @unittest.skipUnless(
        (DEST / "incentives.csv").exists(), "run threshold_cash.py first"
    )
    def test_incentives(self):
        a = pd.read_csv(DEST / "incentives.csv")
        s = a.query(
            'strategy=="catboost_2.5" and offer=="100_TWD" and share==0.5 and spread==0 and uptake==0.5'
        ).iloc[0]
        self.assertAlmostEqual(
            s.vs_no_reward,
            s.institution_change
            - s.baseline * (s.institution_change + s.subsidy) / s.uptake,
        )
        self.assertAlmostEqual(
            s.max_reward_per_participant * 38 * s.uptake, s.vs_no_reward + s.subsidy
        )
