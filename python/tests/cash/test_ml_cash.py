import unittest

import numpy as np
from sinopac.cash.ml_cash import features, folds, historical, inspect, invert, walk

from .sample_book import HAS_BOOK, sample_book


class TestML(unittest.TestCase):
    def test_prefix(self):
        c = np.array([[10, 20], [9, 13], [12, 20], [5, 20], [8, 8], [6, 32], [10, 20]])
        full = inspect(c, 17)
        part = inspect(c[:5], 17)
        for left, right in zip(part, full):
            np.testing.assert_equal(left, right[full[0] + full[2] < 5])
        for t, j, h, a, r in zip(*full):
            self.assertAlmostEqual(r, min(1, c[t + 1 : t + h + 1, j].min() / c[t, j]))

    def test_benchmark(self):
        cash = np.array([[10], [5], [15], [12], [1]])
        p, q = historical(
            cash,
            np.array([3, 3]),
            np.array([0, 0]),
            np.array([2, 1]),
            np.array([0.6, 0.6]),
        )
        np.testing.assert_allclose(p, [0.5, 1 / 3])
        np.testing.assert_allclose(q, [0.525, 0.53])

    def test_persona(self):
        b = sample_book()
        groups = folds(b, "lgb_persona")
        assert len(groups) == 20
        for tr, te in groups:
            assert (tr != te).all() and te.sum() == 2 and (te[:20] == te[20:]).all()

    def test_bisection(self):
        target = invert(
            lambda x: x[:, -1] ** 2, np.zeros((4, 2)), np.array([0.01, 0.25])
        )
        np.testing.assert_allclose(target[:, 0], [0.1, 0.5], atol=1 / 65536)

    @unittest.skipUnless(HAS_BOOK, "requires original account and market features")
    def test_future_cash(self):
        b = sample_book()
        x = features(b)[:13]
        c = b.cash[:13].copy()
        groups = folds(b, "lgb")
        a = walk("lgb", x, inspect(c, 11), inspect(c, 12), groups)[1]
        c[9:] = 100
        x[9:] = 0
        d = walk("lgb", x, inspect(c, 11), inspect(c, 12), groups)[1]
        np.testing.assert_equal(a[:, :9], d[:, :9])
        assert (np.diff(a, axis=0) >= 0).all()
