import unittest
import numpy as np
from sinopac.cash.idle_cash import Trial, UNIT, cost, search, shares, repeat

from .sample_book import HAS_BOOK, sample_book


class TestCash(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.book = sample_book()

    def test_fees(self):
        q = np.array([0, 1, 999, 1000, 2000])
        p = UNIT * 10
        np.testing.assert_array_equal((cost(q, p) - p * q) // UNIT, [0, 1, 14, 20, 29])
        np.testing.assert_array_equal(shares(cost(q, p), p), q)
        np.testing.assert_array_equal(shares(cost(q[1:], p) - 1, p), q[1:] - 1)

    @unittest.skipUnless(HAS_BOOK, "requires licensed prices and original account records")
    def test_original(self):
        trial = Trial(self.book, 60, 60, 242)
        row, d = trial.run(1.0, 0.0, "all_reserved", "full")
        self.assertEqual(row["affected"], 0)
        self.assertEqual(row["fees"], 0)
        for model, ret, dd in [
            ("sol", 26.43666073, -9.52615762),
            ("terra", 21.76888599, -19.63815707),
        ]:
            group = d[d.account.str.startswith(model)]
            self.assertAlmostEqual(group.return_pct.mean(), ret)
            self.assertAlmostEqual(group.mdd_pct.mean(), dd)
        self.assertAlmostEqual(
            repeat(self.book, 60, 0.0, 0.0, "base", 60, 0)["return_pct"],
            row["return_pct"],
        )

    def test_boundaries(self):
        t = Trial(self.book, 60, 60, 121)
        h, l, c = t.boundaries()
        q = shares(h, t.p)
        assert np.all(t.gap(q - 1) == 0)
        assert np.all((t.gap(q) > 0) | (q > t.quantity(1.0, 1.0)))
        score, x, y = search([t], [0])[0]
        assert np.all(t.gap(t.quantity(x, y)) == 0)
        for a, r in np.random.default_rng(10).random((200, 2)):
            q = t.quantity(a, a * (1 - r))
            if not t.gap(q).any():
                self.assertLessEqual(np.mean(cost(q, t.p) / self.book.initial), score)

    def test_signal(self):
        t = Trial(self.book, 20, 20, 242)
        assert np.all(t.low == self.book.cash[:20].min(axis=0))
        assert np.all(
            cost(t.quantity(0.5, 0.25), t.p)
            <= np.minimum(t.low * 0.5, t.current * 0.25)
        )
        assert np.all(cost(t.quantity(1.0, 1.0), t.p) <= self.book.cash[20])


class TestExpanding(unittest.TestCase):
    def test_windows(self):
        from sinopac.cash.online_cash import fit

        cash = np.array([[100, 100], [30, 85], [90, 70], [45, 80], [70, 95]])
        for n in range(2, len(cash) + 1):
            results = fit(cash[:n])
            self.assertEqual([r[0] for r in results], list(range(1, n + 1)))
            for w, x, y, score in results:
                current = cash[: n - 1]
                low = np.array(
                    [cash[max(i - w + 1, 0) : i + 1].min(axis=0) for i in range(n - 1)]
                )
                future = np.array([cash[i + 1 : n].min(axis=0) for i in range(n - 1)])
                budget = np.minimum(x * low, y * current)
                self.assertTrue(np.all(budget <= future + 1e-8))
                self.assertAlmostEqual(score, (budget / current).mean())
                for a in np.unique(np.minimum(1.0, future / low)):
                    cap = np.min(np.where(a * low > future + 1e-9, future / current, a))
                    self.assertLessEqual(
                        np.minimum(a * low / current, cap).mean(), score + 1e-9
                    )

    def test_first_day(self):
        from sinopac.cash.online_cash import fit

        self.assertEqual(fit(np.array([[100]])), [])
