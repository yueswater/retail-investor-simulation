"""
Tests for sinopac/bias/hypothesis_tests.py. Expected values are worked
out by hand (see the comments) or by an independent computation
(statsmodels, bias_scorecard.herding_correlation, direct enumeration).
"""
from __future__ import annotations

import json
import math
import sqlite3
import sys
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pandas as pd
import pytest
import statsmodels.api as sm
from statsmodels.stats.multitest import multipletests


from sinopac.bias import bias_scorecard as bs  # noqa: E402
from sinopac.bias import hypothesis_tests as ht  # noqa: E402

S = bs.MONEY_SCALE


# ---------------------------------------------------------------------
# Sign-flip test
# ---------------------------------------------------------------------


def test_sign_flip_exact_enumeration_known_answers():
    # signed sums of (1, 2, 3): +-6, +-4, +-2, 0, 0 -> only the two +-6 patterns reach |mean| = 2
    assert ht.sign_flip_test([1.0, 2.0, 3.0]) == pytest.approx(2 / 8)
    # (1, 1, -1): every pattern has |sum| >= 1
    assert ht.sign_flip_test([1.0, 1.0, -1.0]) == pytest.approx(1.0)
    # 20 equal values: still exact (2^20 patterns), only all-plus and all-minus reach the observed mean
    assert ht.sign_flip_test(np.ones(20)) == pytest.approx(2 / 2 ** 20)
    # matches a direct enumeration on an irregular example
    x = np.array([0.3, -1.2, 2.5, 0.7, 1.1, -0.4, 0.9])
    signs = np.array(np.meshgrid(*[[1.0, -1.0]] * len(x))).reshape(len(x), -1).T
    direct = np.mean(np.abs((signs * x).mean(axis=1)) >= abs(x.mean()) - 1e-12)
    assert ht.sign_flip_test(x) == pytest.approx(direct)


def test_sign_flip_random_branch_is_seeded_and_never_zero():
    x = np.full(25, 3.0)                              # 21+ values: 100,000 random patterns
    p = ht.sign_flip_test(x)
    assert p == ht.sign_flip_test(x)                  # same seed, same answer
    assert p > 0 and p == pytest.approx(1 / (ht.N_SIGN_FLIP_MC + 1))   # only the observed pattern counts
    y = np.random.default_rng(3).normal(size=30)
    assert ht.sign_flip_test(y, seed=1) == ht.sign_flip_test(y, seed=1)
    assert 0 < ht.sign_flip_test(y, seed=1) <= 1


def test_existing_sign_flip_callers_unchanged():
    # bias_scorecard's own default: exact up to 16, 20,000 random patterns above
    rng = np.random.default_rng(bs.SEED)
    p = bs.sign_flip_p_value(np.full(17, 1.0), rng)
    assert p == pytest.approx(1 / (bs.N_PERMUTATION_MC + 1))
    assert bs.sign_flip_p_value(np.ones(8), None) == pytest.approx(2 / 2 ** 8)


# ---------------------------------------------------------------------
# Holm, verdicts, MDE
# ---------------------------------------------------------------------


def test_holm_known_example_monotone_and_capped():
    # sorted 0.005, 0.01, 0.03, 0.04 -> 4x, 3x, 2x, 1x = 0.02, 0.03, 0.06, 0.04 -> running max 0.06
    p = [0.01, 0.04, 0.03, 0.005]
    adj = ht.holm_adjust(p)
    assert adj == pytest.approx([0.03, 0.06, 0.06, 0.02])
    assert adj == pytest.approx(multipletests(p, method="holm")[1])
    order = np.argsort(p)
    assert np.all(np.diff(adj[order]) >= 0)          # monotone in the raw p-values
    assert ht.holm_adjust([0.5, 0.6]) == pytest.approx([1.0, 1.0])     # 2 x 0.5 = 1, capped; max carries
    assert ht.holm_adjust([0.9, 0.8, 0.7]).max() == 1.0
    out = ht.holm_adjust([0.01, np.nan, 0.04])        # NaN rows do not count: m = 2
    assert out[0] == pytest.approx(0.02) and math.isnan(out[1]) and out[2] == pytest.approx(0.04)
    assert np.isnan(ht.holm_adjust([np.nan])).all()


@pytest.mark.parametrize("p, est, b, side, n, expected", [
    (0.01, 1.0, 0.75, ht.AT_OR_ABOVE, 10, ht.REPRODUCED),
    (0.01, 0.5, 0.75, ht.AT_OR_ABOVE, 10, ht.OPPOSITE),
    (0.01, 0.75, 0.75, ht.AT_OR_ABOVE, 10, ht.REPRODUCED),     # "at or" includes the benchmark itself
    (0.01, 0.75, 0.75, ht.ABOVE, 10, ht.OPPOSITE),
    (0.01, 0.2, 0.0, ht.ABOVE, 10, ht.REPRODUCED),
    (0.01, -0.2, 0.0, ht.ABOVE, 10, ht.OPPOSITE),
    (0.01, -0.2, 0.0, ht.BELOW, 10, ht.REPRODUCED),
    (0.01, 0.2, 0.0, ht.BELOW, 10, ht.OPPOSITE),
    (0.01, 3.0, 4.3, ht.AT_OR_BELOW, 10, ht.REPRODUCED),
    (0.01, 4.3, 4.3, ht.AT_OR_BELOW, 10, ht.REPRODUCED),
    (0.01, 5.0, 4.3, ht.AT_OR_BELOW, 10, ht.OPPOSITE),
    (0.05, 5.0, 4.3, ht.AT_OR_BELOW, 10, ht.UNDETERMINED),      # 0.05 is not below 0.05
    (0.30, -1.0, 0.0, ht.BELOW, 10, ht.UNDETERMINED),
    (0.001, -1.0, 0.0, ht.BELOW, 5, ht.NOT_TESTED),             # n < 6
    (0.001, -1.0, 0.0, ht.BELOW, 6, ht.REPRODUCED),
    (float("nan"), -1.0, 0.0, ht.BELOW, 10, ht.NOT_TESTED),
])
def test_benchmark_verdict(p, est, b, side, n, expected):
    assert ht.benchmark_verdict(p, est, b, side, n) == expected


def test_difference_verdict():
    assert ht.difference_verdict(0.01, 0.3, 8) == ht.HIGHER
    assert ht.difference_verdict(0.01, -0.3, 8) == ht.LOWER
    assert ht.difference_verdict(0.2, -0.3, 8) == ht.NO_DIFFERENCE
    assert ht.difference_verdict(0.01, -0.3, 5) == ht.NOT_TESTED


def test_minimum_detectable_effect_values():
    for n, d in ((10, 1.00), (20, 0.66), (30, 0.53), (100, 0.28)):
        assert round(ht.mde_in_sd(n), 2) == d, n
    x = np.array([1.0, 2.0, 4.0, 7.0, 7.5, 9.0, 3.0, 2.0, 1.0, 0.0])
    assert ht.minimum_detectable_effect(x) == pytest.approx(ht.mde_in_sd(10) * x.std(ddof=1))
    assert math.isnan(ht.minimum_detectable_effect([1.0]))


def test_h5_combination_and_counts():
    R, O, U, N = ht.REPRODUCED, ht.OPPOSITE, ht.UNDETERMINED, ht.NOT_TESTED
    assert ht.combine_h5(R, O) == R and ht.combine_h5(O, R) == R and ht.combine_h5(U, R) == R
    assert ht.combine_h5(O, U) == O and ht.combine_h5(N, O) == O
    assert ht.combine_h5(U, U) == U and ht.combine_h5(U, N) == U
    assert ht.combine_h5(N, N) == N
    assert ht.count_verdicts([R, R, O, U, N, N, N, U]) == {R: 2, O: 1, U: 2, N: 3}


# ---------------------------------------------------------------------
# Fixed-effects linear probability model
# ---------------------------------------------------------------------


def make_panel(n_agents: int, n_days: int, effect: float, seed: int, max_pos: int = 3,
               drop_share: float = 0.2) -> pd.DataFrame:
    """Unbalanced agent x day panel with 1..max_pos positions per agent-day."""
    rng = np.random.default_rng(seed)
    a_eff = rng.normal(0, 0.05, n_agents)
    t_eff = rng.normal(0, 0.05, n_days)
    rows = []
    for a in range(n_agents):
        for t in range(n_days):
            if rng.random() < drop_share:
                continue
            for _ in range(int(rng.integers(1, max_pos + 1))):
                gain = float(rng.random() < 0.5)
                p = 0.15 + effect * gain + a_eff[a] + t_eff[t]
                rows.append(dict(agent_id=f"a{a:02d}", day=20250101 + t, gain=gain,
                                 sell=float(rng.random() < min(max(p, 0.0), 1.0))))
    return pd.DataFrame(rows)


def dummy_regression(panel: pd.DataFrame, outcome: str, regressors: list[str]):
    agents = pd.get_dummies(panel["agent_id"], prefix="a", dtype=float)
    days = pd.get_dummies(panel["day"], prefix="d", dtype=float).iloc[:, 1:]
    x = pd.concat([panel[regressors].astype(float), agents, days], axis=1)
    return sm.OLS(panel[outcome].astype(float), x).fit(cov_type="cluster",
                                                       cov_kwds={"groups": pd.factorize(panel["agent_id"])[0]})


def test_fe_lpm_equals_dummy_variable_regression():
    panel = make_panel(8, 15, 0.2, seed=11)
    fit = ht.fe_lpm(panel, "sell", ["gain"])
    ref = dummy_regression(panel, "sell", ["gain"])
    assert fit["coef"][0] == pytest.approx(ref.params["gain"], rel=1e-9, abs=1e-12)
    assert fit["se"][0] == pytest.approx(ref.bse["gain"], rel=1e-8)
    assert fit["n_clusters"] == 8 and fit["n_obs"] == len(panel) and fit["df"] == 7
    # p and interval from t(G - 1)
    from scipy import stats
    t = fit["coef"][0] / fit["se"][0]
    assert fit["p"][0] == pytest.approx(2 * stats.t.sf(abs(t), 7))
    assert fit["ci_high"][0] - fit["coef"][0] == pytest.approx(stats.t.ppf(0.975, 7) * fit["se"][0])
    # two regressors (the interaction model)
    panel["grp"] = panel["agent_id"].isin(["a00", "a01", "a02", "a03"]).astype(float)
    panel["inter"] = panel["gain"] * panel["grp"]
    fit2 = ht.fe_lpm(panel, "sell", ["gain", "inter"])
    ref2 = dummy_regression(panel, "sell", ["gain", "inter"])
    assert fit2["coef"] == pytest.approx(ref2.params[["gain", "inter"]].to_numpy(), rel=1e-9, abs=1e-12)
    assert fit2["se"] == pytest.approx(ref2.bse[["gain", "inter"]].to_numpy(), rel=1e-8)


def test_fe_lpm_recovers_planted_effect():
    panel = make_panel(30, 60, 0.25, seed=5)
    fit = ht.fe_lpm(panel, "sell", ["gain"])
    assert fit["coef"][0] == pytest.approx(0.25, abs=0.03)
    assert fit["ci_low"][0] < 0.25 < fit["ci_high"][0] and fit["p"][0] < 1e-6
    null = ht.fe_lpm(make_panel(30, 60, 0.0, seed=6), "sell", ["gain"])
    assert abs(null["coef"][0]) < 0.03


def test_fe_lpm_without_variation_returns_nan():
    panel = pd.DataFrame({"agent_id": ["a", "a", "b", "b"], "day": [1, 2, 1, 2], "gain": [1.0, 0.0, 1.0, 0.0],
                          "sell": [1.0, 0.0, 0.0, 1.0]})
    fit = ht.fe_lpm(panel, "sell", ["gain"])       # gain is a pure day effect
    assert math.isnan(fit["coef"][0]) and math.isnan(fit["se"][0])
    assert math.isnan(ht.fe_lpm(panel.iloc[0:0], "sell", ["gain"])["coef"][0])


def test_gamma_equals_difference_of_separate_betas():
    """Every agent-day holds exactly one gain and one loss position, so the
    centred Gain is orthogonal to the agent and day dummies, and the pooled
    interaction coefficient equals beta(other) - beta(base) exactly."""
    rng = np.random.default_rng(2)
    rows = []
    for g, prefix in ((0.0, "n"), (1.0, "d")):
        for a in range(6):
            for t in range(20):
                for gain in (1.0, 0.0):
                    rows.append(dict(agent_id=f"{prefix}{a}", grp=g, day=t, gain=gain,
                                     sell=float(rng.random() < 0.1 + 0.2 * gain * (1 + g))))
    panel = pd.DataFrame(rows)
    panel["inter"] = panel["gain"] * panel["grp"]
    pooled = ht.fe_lpm(panel, "sell", ["gain", "inter"])
    b_base = ht.fe_lpm(panel[panel["grp"] == 0], "sell", ["gain"])["coef"][0]
    b_other = ht.fe_lpm(panel[panel["grp"] == 1], "sell", ["gain"])["coef"][0]
    assert pooled["coef"][0] == pytest.approx(b_base, abs=1e-12)
    assert pooled["coef"][1] == pytest.approx(b_other - b_base, abs=1e-12)


# ---------------------------------------------------------------------
# Herding and the circular-shift test
# ---------------------------------------------------------------------


def random_directions(n_agents: int, n_days: int, seed: int, p_nan: float = 0.2) -> np.ndarray:
    rng = np.random.default_rng(seed)
    v = rng.choice([-1.0, 0.0, 1.0], size=(n_agents, n_days), p=[0.2, 0.6, 0.2])
    v[rng.random(v.shape) < p_nan] = np.nan
    return v


def test_herding_matrix_matches_scorecard_function():
    v = random_directions(7, 40, seed=1)
    v[3] = np.where(np.isnan(v[3]), np.nan, 0.0)          # a constant series: its pairs are undefined
    v[5, 3:] = np.nan                                     # fewer than 3 common days with anyone
    series = {f"x{i}": pd.Series(v[i], index=range(40)) for i in range(7)}
    assert ht.herding_matrix(v) == pytest.approx(bs.herding_correlation(series))
    ids, mat = ht.direction_matrix(series)
    assert ids == sorted(series) and np.array_equal(np.isnan(mat), np.isnan(v))


def test_circular_shift_test():
    base = random_directions(1, 120, seed=4)[0]
    aligned = np.vstack([base] * 8)
    obs, p, n_def, _ = ht.circular_shift_test(aligned)
    assert obs == pytest.approx(1.0) and n_def == 28
    assert p < 0.01
    assert (obs, p) == ht.circular_shift_test(aligned)[:2]        # seeded: reproducible
    rng = np.random.default_rng(9)                                  # the same series, shifted independently
    shifted = np.vstack([np.roll(base, int(k)) for k in rng.integers(0, 120, size=8)])
    obs_s, p_s, _, _ = ht.circular_shift_test(shifted)
    assert abs(obs_s) < 0.3 and p_s > 0.05
    assert ht.circular_shift_test(shifted, seed=1)[1] == ht.circular_shift_test(shifted, seed=1)[1]
    assert ht.usable_direction_agents(aligned) == 8
    assert ht.usable_direction_agents(np.zeros((3, 10))) == 0


# ---------------------------------------------------------------------
# Paired families
# ---------------------------------------------------------------------


def paired_agents() -> pd.DataFrame:
    rows = []
    for i in range(1, 9):                         # neutral 1..8
        rows.append(dict(agent_id=f"neutral-{i:02d}", group="neutral", agent_number=i, x=float(i)))
    for i in (2, 3, 4, 5, 6, 7, 8, 9):            # demographic 2..9: 9 has no neutral partner
        rows.append(dict(agent_id=f"demographic-{i:02d}", group="demographic", agent_number=i,
                         x=np.nan if i == 5 else float(i) + 0.5 * i))
    return pd.DataFrame(rows)


def test_paired_differences_use_common_numbers_and_drop_nan():
    d, numbers = ht.paired_differences(paired_agents(), "demographic", "neutral", "x")
    assert numbers.tolist() == [2, 3, 4, 6, 7, 8]          # 1 and 9 unpaired, 5 is NaN
    assert d == pytest.approx([0.5 * i for i in (2, 3, 4, 6, 7, 8)])


def test_exploratory_regression_on_persona_scores(tmp_path):
    rng = np.random.default_rng(8)
    n = 24
    age = rng.integers(1, 6, n)
    edu = rng.integers(1, 6, n)
    inc = rng.integers(1, 6, n)
    cats = {v: [f"{v} level {k}" for k in range(1, 6)] for v in ("age", "education", "household_income")}
    yaml_path = tmp_path / "dist.yaml"
    yaml_path.write_text(json.dumps({"variables": {v: {"categories": [{"label": lab} for lab in labs]}
                                                   for v, labs in cats.items()}}), encoding="utf-8")
    personas = pd.DataFrame({"agent_id": [f"demographic-{i:02d}" for i in range(1, n + 1)],
                             "age": [cats["age"][k - 1] for k in age],
                             "education": [cats["education"][k - 1] for k in edu],
                             "household_income": [cats["household_income"][k - 1] for k in inc],
                             "household_type": "x"})
    csv_path = tmp_path / "personas.csv"
    personas.to_csv(csv_path, index=False)
    d = 0.3 * age - 0.1 * inc + rng.normal(0, 0.1, n)
    rows = []
    for i in range(1, n + 1):
        base = {c: 0.0 for c in ht.PAIRED_METRICS.values()}
        rows.append(dict(agent_id=f"neutral-{i:02d}", group="neutral", agent_number=i, **base))
        rows.append(dict(agent_id=f"demographic-{i:02d}", group="demographic", agent_number=i,
                         **{**base, "timing_effect": float(d[i - 1])}))
    card = SimpleNamespace(agents=pd.DataFrame(rows))
    out = pd.DataFrame(ht.exploratory_rows(card, csv_path, yaml_path))
    h2 = out[out["hypothesis"] == "H2"].reset_index(drop=True)
    ref = sm.OLS(d, sm.add_constant(np.column_stack([age, edu, inc]).astype(float))).fit(cov_type="HC3")
    assert h2["estimate"].to_numpy() == pytest.approx(ref.params[1:])
    assert h2["se"].to_numpy() == pytest.approx(ref.bse[1:])
    assert h2["p_value"].to_numpy() == pytest.approx(ref.pvalues[1:])
    assert (h2["n"] == n).all() and len(h2) == 3
    small = SimpleNamespace(agents=card.agents[card.agents["agent_number"] <= 19])
    skipped = pd.DataFrame(ht.exploratory_rows(small, csv_path, yaml_path))
    assert len(skipped) == len(ht.PAIRED_METRICS) and skipped["note"].str.contains("skipped: n = 19").all()


def test_persona_scores_follow_the_config_category_order(tmp_path):
    sample = tmp_path / "personas.csv"
    sample.write_text(
        'agent_id,age,education,household_income,household_type\n'
        'demographic-01,between 20 and 30 years old,senior high school or vocational high school,'
        '"between NT$587,000 and NT$882,000",a nuclear family of parents and unmarried children\n',
        encoding="utf-8",
    )
    scores = ht.load_persona_scores(sample, ht.DEFAULT_PERSONA_DISTRIBUTIONS)
    row = scores.set_index("agent_id").loc["demographic-01"]
    # demographic-01: 20-30 years old (1st), senior high school (3rd), NT$587,000-882,000 (2nd quintile)
    assert (row["age"], row["education"], row["household_income"]) == (1, 3, 2)
    assert scores[["age", "education", "household_income"]].notna().all().all()


# ---------------------------------------------------------------------
# End to end on a synthetic run directory
# ---------------------------------------------------------------------
# 10 agents per group, 30 trading days, no fees. Every agent buys 1,000 UP
# (rising) and 1,000 DN (falling) on D1. The groups then differ, so that each
# family sees its own planted effect:
#   retail       sells all UP at a gain on day 5 + n (n = agent number) and never
#                sells DN; odd numbers add 1,000 DN at a loss on D3, while UP is
#                still held at a gain (on a day with only losses the day fixed
#                effect would absorb the add). Sells only winners (planted H3),
#                adds only to losers (planted H4).
#   neutral      the mirror image: sells all DN at a loss on day 5 + n and never
#                sells UP; odd numbers add 1,000 UP at a gain on D3. Sells only
#                losers, adds only to winners (H3 and H4 on the opposite side).
#   demographic  the neutral orders plus 1,000 FL (flat price) on D1, never sold.
#                FL is always flat, so it adds no position-day and the LPMs equal
#                neutral's; it adds exactly one holding on every day with holdings.
# So every agent holds one to three stocks (mean_n_holdings below 4.3, planted
# H8 in every group). Family 1 (retail) reproduces H3 and H8; the neutral and
# demographic control tables give H3 the verdict opposite; Family 2 (retail -
# neutral) finds a higher selling gamma and no difference in holdings; Family 3
# (demographic - neutral) finds one more holding and a zero gamma. Fills settle
# the next day at that day's close.

E2E_DAYS = [int(d.strftime("%Y%m%d")) for d in pd.bdate_range("2025-01-06", periods=30)]
E2E_CLOSE = {"UP": [100 + 2 * i for i in range(30)], "DN": [100 - i for i in range(30)], "FL": [100] * 30}
E2E_CAPITAL = 1_000_000


def _iso(d: int) -> str:
    s = str(d)
    return f"{s[:4]}-{s[4:6]}-{s[6:]}"


def e2e_orders(group: str, number: int) -> list[tuple[int, str, str, int]]:
    """(decision day index 0..28, ticker, side, shares)."""
    orders = [(0, "UP", "BUY", 1000), (0, "DN", "BUY", 1000)]
    if group == "retail":                      # sells the winner, adds to the loser
        orders.append((4 + number, "UP", "SELL", 1000))
        if number % 2:
            orders.append((2, "DN", "BUY", 1000))
    else:                                      # neutral and demographic: sells the loser, adds to the winner
        orders.append((4 + number, "DN", "SELL", 1000))
        if number % 2:
            orders.append((2, "UP", "BUY", 1000))
        if group == "demographic":             # one more holding, always flat
            orders.append((0, "FL", "BUY", 1000))
    return orders


def build_e2e(tmp: Path) -> tuple[Path, Path]:
    mkt = tmp / "market.sqlite"
    con = sqlite3.connect(mkt)
    con.executescript("""
        CREATE TABLE market_daily_bars (ticker TEXT, market TEXT, trade_date INTEGER, close INTEGER,
            volume INTEGER, vwap INTEGER);
        CREATE TABLE trading_calendar (market TEXT, trade_date INTEGER, is_trading_day INTEGER);
        CREATE TABLE market_indices (index_code TEXT, market TEXT, trade_date INTEGER, close INTEGER);
        CREATE TABLE market_sqlite_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
    """)
    con.executemany("INSERT INTO market_sqlite_meta VALUES (?, ?)",
                    [("start", _iso(E2E_DAYS[0])), ("end", _iso(E2E_DAYS[-1]))])
    con.executemany("INSERT INTO trading_calendar VALUES ('TWSE', ?, 1)", [(d,) for d in E2E_DAYS])
    for ticker, closes in E2E_CLOSE.items():
        con.executemany("INSERT INTO market_daily_bars VALUES (?, 'TWSE', ?, ?, 1000, ?)",
                        [(ticker, d, c * S, c * S) for d, c in zip(E2E_DAYS, closes)])
    con.executemany("INSERT INTO market_indices VALUES ('TWSE:TAIEX', 'TWSE', ?, ?)",
                    [(E2E_DAYS[0], 1000 * S), (E2E_DAYS[-1], 1100 * S)])
    con.commit()
    con.close()

    run = tmp / "run"
    run.mkdir()
    bank = sqlite3.connect(run / "bank.sqlite")
    bank.executescript("""
        CREATE TABLE accounts (account_id TEXT PRIMARY KEY, cash_balance INTEGER);
        CREATE TABLE positions (account_id TEXT, ticker TEXT, market TEXT, shares INTEGER, average_cost INTEGER);
        CREATE TABLE orders (order_id INTEGER PRIMARY KEY, account_id TEXT, ticker TEXT, market TEXT, side TEXT,
            shares INTEGER, trade_date INTEGER, settlement_date INTEGER, status TEXT);
        CREATE TABLE trades (trade_id INTEGER PRIMARY KEY, order_id INTEGER, account_id TEXT, ticker TEXT,
            market TEXT, side TEXT, shares INTEGER, execution_price INTEGER, gross_amount INTEGER,
            commission INTEGER, tax INTEGER, net_cash_delta INTEGER, settlement_date INTEGER);
    """)
    exp = sqlite3.connect(run / "experiment_log.sqlite")
    exp.execute("CREATE TABLE experiment_log (id INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT, date TEXT, "
                "model_id TEXT, reasoning_effort TEXT, status TEXT, parsed_response TEXT)")
    st = sqlite3.connect(run / "backtest_state.sqlite")
    st.executescript("""
        CREATE TABLE backtest_prompt_log (experiment_id TEXT, agent_id TEXT, trade_date INTEGER,
            prompt_profile TEXT, snapshot_text TEXT, created_at INTEGER);
        CREATE TABLE backtest_initial_capital (experiment_id TEXT, agent_id TEXT, initial_capital_scaled INTEGER);
    """)
    oid = 0
    for group in bs.GROUPS:
        for number in range(1, 11):
            aid = f"{group}-{number:02d}"
            cash = E2E_CAPITAL * S
            pos: dict[str, list[int]] = {}
            orders = e2e_orders(group, number)
            for day_i, ticker, side, shares in orders:
                oid += 1
                fill_day = day_i + 1
                price = E2E_CLOSE[ticker][fill_day] * S
                gross = shares * price
                bank.execute("INSERT INTO orders VALUES (?, ?, ?, 'TWSE', ?, ?, ?, ?, 'FILLED')",
                             (oid, aid, ticker, side, shares, E2E_DAYS[day_i], E2E_DAYS[fill_day]))
                delta = -gross if side == "BUY" else gross
                bank.execute("INSERT INTO trades VALUES (?, ?, ?, ?, 'TWSE', ?, ?, ?, ?, 0, 0, ?, ?)",
                             (oid, oid, aid, ticker, side, shares, price, gross, delta, E2E_DAYS[fill_day]))
                cash += delta
                held, avg = pos.get(ticker, [0, 0])
                if side == "BUY":
                    avg = bs._round_half_up_div(held * avg + gross, held + shares)
                    held += shares
                else:
                    held -= shares
                pos[ticker] = [held, avg]
            bank.execute("INSERT INTO accounts VALUES (?, ?)", (aid, cash))
            for ticker, (held, avg) in pos.items():
                if held:
                    bank.execute("INSERT INTO positions VALUES (?, ?, 'TWSE', ?, ?)", (aid, ticker, held, avg))
            for day_i in range(29):                  # no call on the last day
                parsed = {"orders": [{"market": "TWSE", "ticker": t, "action": side, "shares": sh, "reason": ""}
                                     for d, t, side, sh in orders if d == day_i], "hold_reason": "hold"}
                exp.execute("INSERT INTO experiment_log (agent_id, date, model_id, reasoning_effort, status, "
                            "parsed_response) VALUES (?, ?, 'test-model', 'medium', 'OK', ?)",
                            (aid, _iso(E2E_DAYS[day_i]), json.dumps(parsed)))
            st.execute("INSERT INTO backtest_initial_capital VALUES ('x', ?, ?)", (aid, E2E_CAPITAL * S))
    for c in (bank, exp, st):
        c.commit()
        c.close()
    return run, mkt


@pytest.fixture(scope="module")
def e2e(tmp_path_factory):
    tmp = tmp_path_factory.mktemp("e2e")
    run, mkt = build_e2e(tmp)
    card = bs.compute_scorecard(run, mkt, None)
    table, meta = ht.run_hypothesis_tests(run, mkt, capital_csv=None, personas_csv=None, distributions_yaml=None,
                                          card=card)
    return table, meta, tmp, card


def _row(table, family, hyp, role="primary"):
    r = table[(table["family"] == family) & (table["hypothesis"] == hyp) & (table["role"] == role)]
    assert len(r) == 1, (family, hyp, role)
    return r.iloc[0]


BENCHMARK_FAMILIES = (("F1", "retail"), ("C-neutral", "neutral"), ("C-demographic", "demographic"))


def _group_mean(card, group, column):
    v = card.agents.loc[card.agents["group"] == group, column].astype(float)
    return float(v.dropna().mean()) if v.notna().any() else float("nan")


def test_family_layout_constants():
    assert ht.EXPERIMENTAL_GROUP == "retail" and ht.BASE_GROUP == "neutral"
    assert ht.CONTROL_FAMILIES == (("C-neutral", "neutral"), ("C-demographic", "demographic"))
    assert ht.DIFF_FAMILIES == (("F2", "retail"), ("F3", "demographic"))


def test_e2e_family_codes_and_comparisons(e2e):
    table = e2e[0]
    assert list(dict.fromkeys(table["family"])) == ["F1", "C-neutral", "C-demographic", "F2", "F3", "exploratory"]
    comps = {f: set(table.loc[(table["family"] == f) & (table["role"] == "primary"), "comparison"])
             for f in ("F1", "C-neutral", "C-demographic", "F2", "F3")}
    assert comps == {"F1": {"retail vs benchmark"}, "C-neutral": {"neutral vs benchmark"},
                     "C-demographic": {"demographic vs benchmark"}, "F2": {"retail - neutral"},
                     "F3": {"demographic - neutral"}}


@pytest.mark.parametrize("family, group", BENCHMARK_FAMILIES)
def test_e2e_benchmark_families_use_their_own_group(e2e, family, group):
    """Family 1 is the retail group, the control tables the neutral and the
    demographic group: every estimate equals that group's scorecard value."""
    table, _, _, card = e2e
    for hid, (col, b, side) in ht.FAMILY1_AGENT_LEVEL.items():
        r = _row(table, family, hid)
        assert r["n"] == int(card.agents.loc[card.agents["group"] == group, col].notna().sum())
        if r["n"]:
            assert r["estimate"] == pytest.approx(_group_mean(card, group, col), rel=1e-12), hid
        assert r["benchmark"] == b and r["predicted_side"] == side
    panel = ht.position_day_panel(card, (group,))
    assert set(panel["group"]) == {group}
    for hid, (outcome, reg, _, _) in ht.DISPOSITION_MODELS.items():
        assert _row(table, family, hid)["estimate"] == pytest.approx(ht.fe_lpm(panel, outcome, [reg])["coef"][0])
    h9 = _row(table, family, "H9", "descriptive")
    assert h9["comparison"] == group and h9["estimate"] == pytest.approx(_group_mean(card, group, "mean_stock_share"))
    # 8 per-hypothesis verdicts in every benchmark family
    summ = table[(table["family"] == family) & (table["role"] == "summary") & (table["hypothesis"] != "H1-H8")]
    assert sorted(summ["hypothesis"]) == ["H1", "H2", "H3", "H4", "H5", "H6", "H7", "H8"]


def test_e2e_planted_effects_in_family1_and_controls(e2e):
    table, meta, _, _ = e2e
    # retail sells winners and adds to losers: H3 and H4 reproduced in Family 1
    for hid in ("H3", "H4"):
        r = _row(table, "F1", hid)
        assert r["n"] == 10 and r["estimate"] > 0 and r["p_holm"] < 0.05 and r["verdict"] == ht.REPRODUCED
        assert _row(table, "F1", hid, "summary")["verdict"] == ht.REPRODUCED
        # the control groups do the opposite
        for fam in ("C-neutral", "C-demographic"):
            c = _row(table, fam, hid)
            assert c["estimate"] < 0 and c["verdict"] == ht.OPPOSITE
    h8 = _row(table, "F1", "H8")
    assert h8["n"] == 10 and h8["estimate"] < 2.0
    assert h8["p_value"] == pytest.approx(2 / 2 ** 10)          # every agent below 4.3
    assert h8["verdict"] == ht.REPRODUCED and _row(table, "F1", "H8", "summary")["verdict"] == ht.REPRODUCED
    # demographic holds one more (flat) stock on every day with holdings
    assert _row(table, "C-demographic", "H8")["estimate"] == pytest.approx(_row(table, "C-neutral", "H8")["estimate"]
                                                                           + 1.0)
    # attention needs the prompt tables, which this run lacks: no agent has a value
    assert _row(table, "F1", "H5a")["n"] == 0 and _row(table, "F1", "H5", "summary")["verdict"] == ht.NOT_TESTED
    assert meta["model_ids"] == ["test-model"] and meta["reasoning_efforts"] == ["medium"]
    assert meta["agents_by_group"] == {"neutral": 10, "demographic": 10, "retail": 10} and not meta["partial"]


def test_e2e_each_benchmark_family_has_its_own_holm(e2e):
    table = e2e[0]
    prims = {}
    for family, _ in BENCHMARK_FAMILIES:
        prim = table[(table["family"] == family) & (table["role"] == "primary")]
        assert sorted(prim["hypothesis"]) == sorted(ht.FAMILY1_PRIMARY)
        tested = prim["p_value"].notna()
        assert tested.sum() >= 2
        assert prim.loc[tested, "p_holm"].to_numpy() == pytest.approx(ht.holm_adjust(prim.loc[tested, "p_value"]))
        assert prim.loc[~tested, "p_holm"].isna().all()
        prims[family] = prim.loc[tested]
    # a Holm correction shared by two of these families would give other values (the check above has power)
    for a, b in (("F1", "C-neutral"), ("F1", "C-demographic"), ("C-neutral", "C-demographic")):
        pooled = ht.holm_adjust(pd.concat([prims[a], prims[b]])["p_value"])[:len(prims[a])]
        assert not np.allclose(pooled, prims[a]["p_holm"].to_numpy())


def test_e2e_headline_count_is_family1_only(e2e):
    table = e2e[0]
    counts = table[table["hypothesis"] == "H1-H8"]
    assert len(counts) == 1 and counts["family"].iloc[0] == "F1"
    summ = table[(table["family"] == "F1") & (table["role"] == "summary") & (table["hypothesis"] != "H1-H8")]
    assert len(summ) == 8
    expected = ht.count_verdicts(summ["verdict"])
    assert counts["note"].iloc[0] == ", ".join(f"{k}: {v}" for k, v in expected.items())
    assert counts["n"].iloc[0] == 8
    # the planted data make the control verdicts differ, so counting them in would change the line
    all_summ = table[table["family"].isin(("F1", "C-neutral", "C-demographic")) & (table["role"] == "summary")
                     & (table["hypothesis"] != "H1-H8")]
    assert ht.count_verdicts(all_summ["verdict"]) != expected


def test_e2e_family2_is_retail_minus_neutral(e2e):
    table, _, _, card = e2e
    ft = table[(table["family"] == "F2") & (table["role"] == "primary")]
    assert sorted(ft["hypothesis"]) == sorted(["H1", "H2", "H3", "H4", "H5a", "H5b", "H6", "H8", "H9"])
    for hid, col in ht.PAIRED_METRICS.items():
        d, _ = ht.paired_differences(card.agents, "retail", "neutral", col)
        r = _row(table, "F2", hid)
        assert r["n"] == d.size
        if d.size:
            assert r["estimate"] == pytest.approx(d.mean(), abs=1e-12), hid
    # retail sells winners, neutral sells losers: gamma > 0 in selling and in adding
    for hid in ("H3", "H4"):
        g = _row(table, "F2", hid)
        assert g["n"] == 20 and g["estimate"] > 0 and g["verdict"] == ht.HIGHER and "x retail" in g["statistic"]
    assert _row(table, "F2", "H8")["estimate"] == pytest.approx(0.0)     # same holdings
    assert _row(table, "F2", "H8")["verdict"] == ht.NO_DIFFERENCE
    tested = ft["p_value"].notna()
    assert ft.loc[tested, "p_holm"].to_numpy() == pytest.approx(ht.holm_adjust(ft.loc[tested, "p_value"]))
    h7 = _row(table, "F2", "H7", "descriptive")
    assert h7["estimate"] == pytest.approx(_row(table, "F1", "H7")["estimate"])
    assert h7["benchmark"] == pytest.approx(_row(table, "C-neutral", "H7")["estimate"])


def test_e2e_family3_is_demographic_minus_neutral(e2e):
    table, _, _, card = e2e
    ft = table[(table["family"] == "F3") & (table["role"] == "primary")]
    assert sorted(ft["hypothesis"]) == sorted(["H1", "H2", "H3", "H4", "H5a", "H5b", "H6", "H8", "H9"])
    for hid, col in ht.PAIRED_METRICS.items():
        d, _ = ht.paired_differences(card.agents, "demographic", "neutral", col)
        r = _row(table, "F3", hid)
        assert r["n"] == d.size
        if d.size:
            assert r["estimate"] == pytest.approx(d.mean(), abs=1e-12), hid
    # one more flat holding, same position-days as neutral
    h8 = _row(table, "F3", "H8")
    assert h8["estimate"] == pytest.approx(1.0) and h8["p_value"] == pytest.approx(2 / 2 ** 10)
    assert h8["verdict"] == ht.HIGHER
    for hid in ("H3", "H4"):
        g = _row(table, "F3", hid)
        assert g["n"] == 20 and g["estimate"] == pytest.approx(0.0, abs=1e-10) and "x demographic" in g["statistic"]
    tested = ft["p_value"].notna()
    assert ft.loc[tested, "p_holm"].to_numpy() == pytest.approx(ht.holm_adjust(ft.loc[tested, "p_value"]))
    h7 = _row(table, "F3", "H7", "descriptive")
    assert h7["estimate"] == pytest.approx(_row(table, "C-demographic", "H7")["estimate"])
    assert h7["benchmark"] == pytest.approx(_row(table, "C-neutral", "H7")["estimate"])


def test_e2e_exploratory_stays_demographic_minus_neutral(e2e):
    table = e2e[0]
    ex = table[table["family"] == "exploratory"]
    assert len(ex) == len(ht.PAIRED_METRICS) and set(ex["comparison"]) == {"demographic - neutral"}


def test_e2e_outputs_written(e2e):
    table, meta, tmp, _ = e2e
    paths = ht.write_outputs(table, meta, tmp / "out")
    csv = pd.read_csv(paths["csv"])
    assert list(csv.columns) == ht.COLUMNS
    assert len(csv) == len(table)
    assert set(csv["family"]) == {"F1", "C-neutral", "C-demographic", "F2", "F3", "exploratory"}
    md = paths["report"].read_text(encoding="utf-8")
    assert (md.index("## Family 1: does the retail group") < md.index("## Control tables")
            < md.index("### Control (C-neutral): neutral vs benchmark")
            < md.index("### Control (C-demographic): demographic vs benchmark")
            < md.index("## Family 2: retail minus neutral") < md.index("## Family 3: demographic minus neutral")
            < md.index("## Exploratory"))
    assert "These two tables do not count towards the headline" in md
    assert "test-model" in md and "reasoning effort: medium" in md and "they react alike" in md
    assert md.count("H1-H8 (") == 1 and "H1-H8 (retail group, the headline count): reproduced:" in md
    assert md.index("H1-H8 (") < md.index("## Control tables")
