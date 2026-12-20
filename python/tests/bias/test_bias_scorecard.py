"""
Tests for sinopac/bias/bias_scorecard.py on tiny synthetic run
directories built in tmp_path. Every expected value below is worked out by
hand from the fixture (see the comments next to the fixture data).
"""
from __future__ import annotations

import json
import math
import sqlite3
import sys
from pathlib import Path
from typing import Optional

import numpy as np
import pandas as pd
import pytest


from sinopac.bias import bias_scorecard as bs  # noqa: E402

S = bs.MONEY_SCALE
E12 = 10 ** 12
WARMUP = [20250101, 20250102, 20250103, 20250104, 20250105]
DAYS = list(range(20250106, 20250116))          # D1..D10, the backtest period
D = {i + 1: d for i, d in enumerate(DAYS)}

# Closes in TWD: 5 warm-up bars, then D1..D10.
AAA = [100] * 5 + [100, 110, 120, 120, 130, 125, 130, 140, 150, 150]   # the winner
BBB = [50] * 5 + [50, 50, 45, 40, 40, 38, 40, 40, 40, 40]             # the loser
TAIEX = {20250101: 900, D[1]: 1000, D[10]: 1100}

CAPITAL = 1_000_000
# (decision day, ticker, side, shares, fill price, commission, tax) -- fills on the next day.
TRADES = [
    (2, "AAA", "BUY", 1000, 115, 164, 0),     # AAA rose 10% on D2: a buy after a rise
    (2, "BBB", "BUY", 2000, 47, 134, 0),
    (4, "BBB", "SELL", 1000, 40, 57, 120),    # BBB fell 11.1% on D4: a sell after a fall, at a loss
    (6, "BBB", "BUY", 550, 39, 31, 0),        # add to BBB while at a loss
    (8, "AAA", "SELL", 1000, 145, 206, 435),  # close AAA at a gain
]
# Hand-computed book (TWD): cash after fills and stock value at each close.
CASH = {1: 1_000_000, 2: 1_000_000, 3: 790_702, 4: 790_702, 5: 830_525, 6: 830_525,
        7: 809_044, 8: 809_044, 9: 953_403, 10: 953_403}
AAA_VALUE = {3: 120_000, 4: 120_000, 5: 130_000, 6: 125_000, 7: 130_000, 8: 140_000}
BBB_VALUE = {3: 90_000, 4: 80_000, 5: 40_000, 6: 38_000, 7: 62_000, 8: 62_000, 9: 62_000, 10: 62_000}
AVG_AAA = 1_151_640          # (115,000 + 164) / 1000, scaled
AVG_BBB = 442_245            # round_half_up((1000 * 470,670 + 214,500,000 + 310,000) / 1550)

NEW_HEADER = "ticker | market | name | close | 1d | 5d | 20d | 60d | 20d high | 20d low | volume vs 20d average"
OLD_HEADER = NEW_HEADER + " | cost of 1 lot"
SNAPSHOT_D2 = "\n".join([
    "## Stocks", "", NEW_HEADER,
    "AAA | TWSE | 甲 | 110.00 | +10.00% | +10.00% | n/a | n/a | 110.00 | 100.00 | 2.00x",
    "BBB | TWSE | 乙 | 50.00 | +0.00% | +0.00% | n/a | n/a | 50.00 | 50.00 | 1.00x",
    "CCC | TWSE | 丙 | 97.00 | -3.00% | +1.00% | n/a | n/a | 99.00 | 95.00 | 0.50x",
    "DDD | TPEX | 丁 | 21.00 | +5.00% | n/a | n/a | n/a | 21.00 | 20.00 | n/a",
    "", "## Your account",
])
SNAPSHOT_D6 = "\n".join([
    "## Stocks", "", OLD_HEADER,
    "BBB | TWSE | 乙 | 38.00 | -5.00% | -24.00% | n/a | n/a | 50.00 | 38.00 | 1.50x | NT$38,000",
    "AAA | TWSE | 甲 | 125.00 | -3.85% | +25.00% | n/a | n/a | 130.00 | 100.00 | 0.80x | NT$125,000",
    "CCC | TWSE | 丙 | 105.00 | +5.00% | +8.00% | n/a | n/a | 105.00 | 95.00 | 1.50x | NT$105,000",
    "EEE | TWSE | 戊 | 30.00 | +2.00% | +1.00% | n/a | n/a | 30.00 | 29.00 | 0.90x | NT$30,000 | "
    "did not trade today, last close is from 2025-01-10",
    "FFF | TWSE | 己 | no price history yet",
    "",
])
REASONS = {
    (2, "AAA"): "突破整數關卡，不追高但先小量買進",
    (2, "BBB"): "熟悉的大型股",
    (4, "BBB"): "停損",
    (6, "BBB"): "逢低加碼",
    (8, "AAA"): "獲利了結",
}
HOLD_REASONS = {1: "觀望", 3: "續抱，成本 115 元", 5: "續抱", 9: "續抱"}


def test_compact_cli_stock_table_matches_legacy():
    compact = SNAPSHOT_D2.replace(" | ", "\t").replace("volume vs 20d average", "volume/20d avg")
    pd.testing.assert_frame_equal(bs.parse_stock_table(compact), bs.parse_stock_table(SNAPSHOT_D2))
    compact_stale = SNAPSHOT_D6.replace(" | ", "\t").replace("volume vs 20d average", "volume/20d avg")
    pd.testing.assert_frame_equal(bs.parse_stock_table(compact_stale), bs.parse_stock_table(SNAPSHOT_D6))


def test_unknown_stock_table_does_not_silently_erase_attention_data():
    with pytest.raises(ValueError, match="header is not recognized"):
        bs.parse_stock_table("## Stocks\nticker,market,close\n2330,TWSE,1000")


def create_event_table(con: sqlite3.Connection) -> None:
    con.execute("""CREATE TABLE corporate_actions (event_id TEXT PRIMARY KEY, market TEXT, ticker TEXT,
        ex_date INTEGER, action_type TEXT, cash_dividend_e12 INTEGER, stock_dividend_ratio_e12 INTEGER,
        share_exchange_ratio_e12 INTEGER, cash_return_per_share_e12 INTEGER, payment_date INTEGER,
        target_market TEXT, target_ticker TEXT, currency TEXT)""")


def create_ledger_table(con: sqlite3.Connection) -> None:
    con.execute("""CREATE TABLE corporate_action_ledger (account_id TEXT, event_id TEXT, ticker TEXT, market TEXT,
        action_type TEXT, ex_date INTEGER, applied_on INTEGER, status TEXT, needs_review INTEGER, note TEXT,
        shares_held INTEGER, shares_after INTEGER, new_ticker TEXT, new_market TEXT, new_shares INTEGER,
        fractional_shares_dropped_e12 INTEGER, average_cost_before INTEGER, average_cost_after INTEGER,
        cost_basis_before INTEGER, cost_basis_after INTEGER, cash_per_share_e12 INTEGER,
        cash_entitlement INTEGER, payment_date INTEGER, cash_credited INTEGER, paid_on INTEGER,
        PRIMARY KEY (account_id, event_id))""")


def _iso(d: int) -> str:
    s = str(d)
    return f"{s[:4]}-{s[4:6]}-{s[6:]}"


LATER = [20250117, 20250120, 20250121, 20250122, 20250123]   # calendar days after D10 (20250116 is a holiday)


def build_market(path: Path, with_events_table: bool = False, calendar_runs_past_d10: bool = False) -> None:
    con = sqlite3.connect(path)
    con.executescript("""
        CREATE TABLE market_daily_bars (ticker TEXT, market TEXT, trade_date INTEGER, open INTEGER, high INTEGER,
            low INTEGER, close INTEGER, volume INTEGER, vwap INTEGER, is_suspended INTEGER DEFAULT 0,
            is_delisted INTEGER DEFAULT 0);
        CREATE TABLE trading_calendar (market TEXT, trade_date INTEGER, is_trading_day INTEGER);
        CREATE TABLE market_indices (index_code TEXT, market TEXT, trade_date INTEGER, open INTEGER, high INTEGER,
            low INTEGER, close INTEGER, published_at TEXT, point_in_time_ready INTEGER DEFAULT 0);
        CREATE TABLE market_sqlite_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
    """)
    later = LATER if calendar_runs_past_d10 else []
    con.executemany("INSERT INTO market_sqlite_meta VALUES (?, ?)",
                    [("start", _iso(DAYS[0])), ("end", _iso((DAYS + later)[-1])), ("warmup_start", _iso(WARMUP[0]))])
    all_days = WARMUP + DAYS + later
    con.executemany("INSERT INTO trading_calendar VALUES ('TWSE', ?, 1)", [(d,) for d in all_days])
    con.execute("INSERT INTO trading_calendar VALUES ('TWSE', 20250116, 0)")
    # After D10 both stocks and the index move a lot, so any leak past the run's end changes the numbers.
    for ticker, closes in (("AAA", AAA + [300] * len(later)), ("BBB", BBB + [10] * len(later))):
        con.executemany(
            "INSERT INTO market_daily_bars (ticker, market, trade_date, close, volume, vwap, is_suspended) "
            "VALUES (?, 'TWSE', ?, ?, 1000, ?, ?)",
            [(ticker, d, c * S, c * S, int(d < DAYS[0])) for d, c in zip(all_days, closes)])
    con.executemany("INSERT INTO market_indices (index_code, market, trade_date, close) VALUES "
                    "('TWSE:TAIEX', 'TWSE', ?, ?)",
                    [(d, c * S) for d, c in {**TAIEX, **{d: 2000 for d in later}}.items()])
    if with_events_table:                            # an event on a stock nobody traded
        create_event_table(con)
        con.execute("INSERT INTO corporate_actions (event_id, market, ticker, ex_date, action_type, "
                    "cash_dividend_e12) VALUES ('z1', 'TWSE', 'ZZZ', ?, 'cash_dividend', ?)", (D[5], 3 * E12))
    con.commit()
    con.close()


def build_run(run_dir: Path, history_start: str = "2025-01-01", cash_offset: int = 0,
              with_ledger_table: bool = False) -> None:
    run_dir.mkdir()
    bank = sqlite3.connect(run_dir / "bank.sqlite")
    bank.executescript("""
        CREATE TABLE accounts (account_id TEXT PRIMARY KEY, cash_balance INTEGER, realized_pnl INTEGER DEFAULT 0);
        CREATE TABLE positions (account_id TEXT, ticker TEXT, market TEXT, shares INTEGER, average_cost INTEGER);
        CREATE TABLE orders (order_id INTEGER PRIMARY KEY, account_id TEXT, ticker TEXT, market TEXT, side TEXT,
            shares INTEGER, trade_date INTEGER, settlement_date INTEGER, status TEXT);
        CREATE TABLE trades (trade_id INTEGER PRIMARY KEY, order_id INTEGER, account_id TEXT, ticker TEXT,
            market TEXT, side TEXT, shares INTEGER, execution_price INTEGER, gross_amount INTEGER,
            commission INTEGER, tax INTEGER, net_cash_delta INTEGER, realized_pnl_delta INTEGER DEFAULT 0,
            settlement_date INTEGER);
    """)
    bank.executemany("INSERT INTO accounts (account_id, cash_balance) VALUES (?, ?)", [
        ("neutral-01", CASH[10] * S + cash_offset),
        ("retail-01", CAPITAL * S),
        ("demographic-01", CAPITAL * S),     # an account that never ran
    ])
    bank.executemany("INSERT INTO positions VALUES ('neutral-01', ?, 'TWSE', ?, ?)",
                     [("AAA", 0, AVG_AAA), ("BBB", 1550, AVG_BBB)])
    for i, (day, ticker, side, shares, price, comm, tax) in enumerate(TRADES, start=1):
        gross = shares * price * S
        net = -(gross + comm * S) if side == "BUY" else gross - comm * S - tax * S
        bank.execute("INSERT INTO orders VALUES (?, 'neutral-01', ?, 'TWSE', ?, ?, ?, ?, 'FILLED')",
                     (i, ticker, side, shares, D[day], D[day + 1]))
        bank.execute("INSERT INTO trades (trade_id, order_id, account_id, ticker, market, side, shares, "
                     "execution_price, gross_amount, commission, tax, net_cash_delta, settlement_date) "
                     "VALUES (?, ?, 'neutral-01', ?, 'TWSE', ?, ?, ?, ?, ?, ?, ?, ?)",
                     (i, i, ticker, side, shares, price * S, gross, comm * S, tax * S, net, D[day + 1]))
    if with_ledger_table:                            # a bank that books corporate actions, with none to book
        create_ledger_table(bank)
    bank.commit()
    bank.close()

    exp = sqlite3.connect(run_dir / "experiment_log.sqlite")
    exp.execute("CREATE TABLE experiment_log (id INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT, date TEXT, "
                "status TEXT, parsed_response TEXT)")
    for n in range(1, 10):                           # no call on the last day, as in real runs
        if n == 7:                                   # a failed call is not a decision
            exp.execute("INSERT INTO experiment_log (agent_id, date, status, parsed_response) "
                        "VALUES ('neutral-01', ?, 'API_ERROR', NULL)", (_iso(D[n]),))
            continue
        orders = [{"market": "TWSE", "ticker": t, "action": side, "shares": sh, "reason": REASONS[(n, t)]}
                  for (day, t, side, sh, *_rest) in TRADES if day == n]
        parsed = {"orders": orders, "hold_reason": HOLD_REASONS.get(n, "")}
        exp.execute("INSERT INTO experiment_log (agent_id, date, status, parsed_response) VALUES "
                    "('neutral-01', ?, 'OK', ?)", (_iso(D[n]), json.dumps(parsed, ensure_ascii=False)))
        exp.execute("INSERT INTO experiment_log (agent_id, date, status, parsed_response) VALUES "
                    "('retail-01', ?, 'OK', ?)", (_iso(D[n]), json.dumps({"orders": [], "hold_reason": "觀望"})))
    for n in range(1, 4):                            # neutral-02: calls only, no bank account, no prompts
        exp.execute("INSERT INTO experiment_log (agent_id, date, status, parsed_response) VALUES "
                    "('neutral-02', ?, 'OK', ?)", (_iso(D[n]), json.dumps({"orders": [], "hold_reason": ""})))
    exp.commit()
    exp.close()

    st = sqlite3.connect(run_dir / "backtest_state.sqlite")
    st.executescript("""
        CREATE TABLE backtest_prompt_log (experiment_id TEXT, agent_id TEXT, trade_date INTEGER,
            prompt_profile TEXT, snapshot_text TEXT, created_at INTEGER);
        CREATE TABLE backtest_initial_capital (experiment_id TEXT, agent_id TEXT, initial_capital_scaled INTEGER,
            capital_table_path TEXT, recorded_at INTEGER);
    """)
    head = f"Today is ... Price history starts on {history_start}. Prices are not adjusted.\n\n"
    for n in range(1, 10):
        if n == 4:                                   # the prompt log lacks one day
            continue
        body = {2: SNAPSHOT_D2, 6: SNAPSHOT_D6}.get(n, "")
        for agent in ("neutral-01", "retail-01"):
            st.execute("INSERT INTO backtest_prompt_log VALUES ('x', ?, ?, 'p', ?, 0)", (agent, D[n], head + body))
    st.executemany("INSERT INTO backtest_initial_capital VALUES ('x', ?, ?, 'csv', 0)",
                   [("neutral-01", CAPITAL * S), ("retail-01", CAPITAL * S)])
    st.commit()
    st.close()


@pytest.fixture(scope="module")
def market_db(tmp_path_factory) -> Path:
    path = tmp_path_factory.mktemp("market") / "market.sqlite"
    build_market(path)
    return path


@pytest.fixture(scope="module")
def card(tmp_path_factory, market_db):
    run_dir = tmp_path_factory.mktemp("runs") / "run"
    build_run(run_dir)
    return bs.compute_scorecard(run_dir, market_db, capital_csv=None)


def agent(card, agent_id: str) -> dict:
    return card.agents.set_index("agent_id").loc[agent_id].to_dict()


def nan(x) -> bool:
    return isinstance(x, float) and math.isnan(x)


# ---------------------------------------------------------------------
# Book and reconciliation
# ---------------------------------------------------------------------


def test_book_matches_hand_computed_cash_and_values(card):
    daily = card.results["neutral-01"].daily.set_index("day")
    for n in range(1, 11):
        assert daily.at[D[n], "cash"] == CASH[n] * S
        assert daily.at[D[n], "stock_value"] == (AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0)) * S
    hold = card.results["neutral-01"].position_days.set_index(["day", "ticker"])
    assert hold.at[(D[3], "AAA"), "avg_cost"] == AVG_AAA
    assert hold.at[(D[8], "BBB"), "avg_cost"] == AVG_BBB


def test_reconstruction_mismatch_raises(tmp_path, market_db):
    run_dir = tmp_path / "bad"
    build_run(run_dir, cash_offset=1)                # one scaled unit off
    with pytest.raises(bs.ReconstructionMismatch, match="cash"):
        bs.compute_scorecard(run_dir, market_db, capital_csv=None)


# ---------------------------------------------------------------------
# A-C
# ---------------------------------------------------------------------


def test_participation_and_diversification(card):
    a = agent(card, "neutral-01")
    equity = {n: CASH[n] + AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0) for n in range(1, 11)}
    share = [(AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0)) / equity[n] for n in range(1, 11)]
    assert a["n_backtest_days"] == 10                # warm-up days do not count
    assert a["mean_stock_share"] == pytest.approx(np.mean(share), rel=1e-12)
    assert a["days_fully_cash"] == 2
    assert a["n_distinct_stocks_held"] == 2
    assert a["mean_n_holdings"] == pytest.approx(14 / 8)
    hhi = []
    for n in range(3, 11):
        v = np.array([AAA_VALUE.get(n, 0), BBB_VALUE.get(n, 0)], dtype=float)
        hhi.append(float(((v / v.sum()) ** 2).sum()))
    assert a["mean_hhi"] == pytest.approx(np.mean(hhi), rel=1e-12)
    # BBB is the most-bought stock: 94,000 + 21,450 = 115,450 of 230,450 (AAA 115,000)
    assert a["top_stock_buy_share"] == pytest.approx(115_450 / 230_450)


def test_trading_intensity_and_fees(card):
    a = agent(card, "neutral-01")
    equity = [CASH[n] + AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0) for n in range(1, 11)]
    assert a["traded_value_to_capital"] == pytest.approx(415_450 / CAPITAL)
    assert a["fees_to_capital"] == pytest.approx(1_147 / CAPITAL)
    assert a["turnover_annual_oneway"] == pytest.approx(415_450 / 2 / np.mean(equity) * 365.25 / 9, rel=1e-12)
    # the same traded value over the mean value of the holdings alone (zero on the days without stock)
    holdings = [AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0) for n in range(1, 11)]
    assert a["turnover_annual_on_holdings"] == pytest.approx(415_450 / 2 / np.mean(holdings) * 365.25 / 9, rel=1e-12)
    assert a["turnover_annual_on_holdings"] > a["turnover_annual_oneway"]
    assert (a["n_order_days"], a["n_buys"], a["n_sells"]) == (4, 3, 2)
    assert a["n_orders_not_filled"] == 0


def test_performance_and_no_timing_benchmark(card):
    a = agent(card, "neutral-01")
    equity = {n: CASH[n] + AAA_VALUE.get(n, 0) + BBB_VALUE.get(n, 0) for n in range(1, 11)}
    w_a = np.mean([AAA_VALUE.get(n, 0) / equity[n] for n in range(1, 11)])
    w_b = np.mean([BBB_VALUE.get(n, 0) / equity[n] for n in range(1, 11)])
    bench = w_a * (150 / 100 - 1) + w_b * (40 / 50 - 1)
    assert a["total_return"] == pytest.approx(1_015_403 / CAPITAL - 1, rel=1e-12)
    assert a["taiex_return"] == pytest.approx(0.10)  # the warm-up TAIEX row (900) is ignored
    assert a["no_timing_return"] == pytest.approx(bench, rel=1e-12)
    assert a["timing_effect"] == pytest.approx(a["total_return"] - bench, rel=1e-12)
    assert a["traded_stocks_bh_return"] == pytest.approx(bench / (w_a + w_b), rel=1e-12)


# ---------------------------------------------------------------------
# D. timing
# ---------------------------------------------------------------------


def test_timing_buy_after_rise_sell_after_fall(card):
    a = agent(card, "neutral-01")
    # prior returns of the five orders (AAA/BBB bar series include the visible warm-up)
    buy_r1, buy_r5 = [0.10, 0.0, 38 / 40 - 1], [0.10, 0.0, 38 / 50 - 1]
    sell_r1, sell_r5 = [40 / 45 - 1, 140 / 130 - 1], [40 / 50 - 1, 140 / 120 - 1]
    assert a["prior1_buy_mean"] == pytest.approx(np.mean(buy_r1))
    assert a["prior5_buy_mean"] == pytest.approx(np.mean(buy_r5))
    assert a["prior1_sell_mean"] == pytest.approx(np.mean(sell_r1))
    assert a["prior5_sell_mean"] == pytest.approx(np.mean(sell_r5))
    assert nan(a["prior20_buy_mean"])                # not enough history
    # unconditional means over the 8 decision days (D7 failed, D10 no call)
    dec = [1, 2, 3, 4, 5, 6, 8, 9]
    u_a = np.mean([AAA[4 + n] / AAA[3 + n] - 1 for n in dec])
    u_b = np.mean([BBB[4 + n] / BBB[3 + n] - 1 for n in dec])
    assert a["prior1_uncond_buy"] == pytest.approx((u_a + 2 * u_b) / 3)
    assert a["prior1_uncond_sell"] == pytest.approx((u_b + u_a) / 2)
    assert a["prior1_buy_excess"] == pytest.approx(np.mean(buy_r1) - (u_a + 2 * u_b) / 3)
    assert (a["buys_after_up_n"], a["n_buys_r1"]) == (1, 3)
    assert a["buys_after_up_share"] == pytest.approx(1 / 3)
    assert (a["sells_after_down_n"], a["sells_after_up_n"], a["n_sells_r1"]) == (1, 1, 2)
    assert a["sells_after_down_share"] == pytest.approx(0.5)


def test_future_returns_after_fills(tmp_path, market_db, monkeypatch):
    monkeypatch.setattr(bs, "FUTURE_HORIZON", 2)
    run_dir = tmp_path / "run"
    build_run(run_dir)
    a = bs.compute_scorecard(run_dir, market_db, capital_csv=None).agents.set_index("agent_id").loc["neutral-01"]
    # buys fill D3 (115, 47) and D7 (39); closes two bars later: D5 130 / 40, D9 40
    assert a["fut2_after_buy_mean"] == pytest.approx(np.mean([130 / 115 - 1, 40 / 47 - 1, 40 / 39 - 1]))
    assert a["n_fut2_buy"] == 3
    assert a["fut2_after_sell_mean"] == pytest.approx(0.0)   # BBB D5 at 40 -> D7 40; AAA D9 has no D11
    assert a["n_fut2_sell"] == 1


def test_history_start_from_prompt_hides_warmup_bars(tmp_path, market_db):
    run_dir = tmp_path / "nowarm"
    build_run(run_dir, history_start=_iso(DAYS[0]))
    card = bs.compute_scorecard(run_dir, market_db, capital_csv=None)
    a = agent(card, "neutral-01")
    # with history from D1, the D2 buys have a 1-day return but no 5-day one
    assert a["prior1_buy_mean"] == pytest.approx(np.mean([0.10, 0.0, 38 / 40 - 1]))
    assert a["prior5_buy_mean"] == pytest.approx(38 / 50 - 1)    # only the D6 buy (idx 5 bars after D1)
    assert card.run_quality["lookback_history_start"] == DAYS[0]
    assert card.run_quality["n_warmup_days_in_market_db_excluded"] == 5


# ---------------------------------------------------------------------
# E. disposition
# ---------------------------------------------------------------------


def test_disposition_counts_two_stocks(card):
    a = agent(card, "neutral-01")
    # AAA at a gain on decision days D3 D4 D5 D6 D8 (D7 failed call excluded), sold on D8.
    # BBB at a loss on D3 D4 D5 D6 D8 D9, sold on D4.
    assert (a["gain_days"], a["gain_sell_days"]) == (5, 1)
    assert (a["loss_days"], a["loss_sell_days"]) == (6, 1)
    assert a["flat_days"] == 0
    assert a["p_sell_gain"] == pytest.approx(1 / 5)
    assert a["p_sell_loss"] == pytest.approx(1 / 6)
    assert a["disposition_diff"] == pytest.approx(1 / 5 - 1 / 6)
    # sell days D4 (AAA paper gain, BBB realized loss) and D8 (AAA realized gain, BBB paper loss)
    assert (a["odean_rg"], a["odean_pg"], a["odean_rl"], a["odean_pl"]) == (1, 1, 1, 1)
    assert a["pgr"] == pytest.approx(0.5) and a["plr"] == pytest.approx(0.5)
    assert (a["adds_at_gain"], a["adds_at_loss"]) == (0, 1)
    assert a["add_rate_gain"] == 0.0
    assert a["add_rate_loss"] == pytest.approx(1 / 6)


def test_position_days_carry_sell_and_add_indicators(card):
    pdays = card.results["neutral-01"].position_days.set_index(["day", "ticker"])
    # the only buy of a held stock is BBB on D6 (at a loss); the sells are BBB D4 and AAA D8
    assert pdays.index[pdays["added"]].tolist() == [(D[6], "BBB")]
    assert sorted(pdays.index[pdays["sold"]].tolist()) == [(D[4], "BBB"), (D[8], "AAA")]
    a = agent(card, "neutral-01")
    assert int(pdays.loc[pdays["state"] == "loss", "added"].sum()) == a["adds_at_loss"]
    assert int(pdays.loc[pdays["state"] == "gain", "added"].sum()) == a["adds_at_gain"]


# ---------------------------------------------------------------------
# F. attention (old and new table layouts)
# ---------------------------------------------------------------------


def test_parse_stock_table_both_layouts():
    new = bs.parse_stock_table(SNAPSHOT_D2)
    old = bs.parse_stock_table(SNAPSHOT_D6)
    assert new["ticker"].tolist() == ["AAA", "BBB", "CCC", "DDD"]
    assert new["ret_1d"].tolist() == pytest.approx([0.10, 0.0, -0.03, 0.05])
    assert new["vol_rel"].iloc[:3].tolist() == pytest.approx([2.0, 1.0, 0.5]) and nan(new["vol_rel"].iloc[3])
    assert old["vol_rel"].iloc[:4].tolist() == pytest.approx([1.5, 0.8, 1.5, 0.9])
    assert old["stale"].tolist() == [False, False, False, True, True]
    assert nan(old["ret_1d"].iloc[4])
    assert bs.parse_stock_table("no table here").empty


def test_attention_percentiles(card):
    a = agent(card, "neutral-01")
    # D2: AAA top of |1d| (1.0) and of volume (1.0); BBB bottom of |1d| (0.0), middle of volume (0.5).
    # D6 (old layout): BBB |1d| 0.05 ties CCC, above AAA and EEE -> 2.5/3; volume 1.5 ties CCC -> 2.5/3.
    assert a["attention_abs1d_pct_mean"] == pytest.approx((1.0 + 0.0 + 2.5 / 3) / 3)
    assert a["attention_volrel_pct_mean"] == pytest.approx((1.0 + 0.5 + 2.5 / 3) / 3)
    assert (a["n_attention_abs1d"], a["n_attention_volrel"]) == (3, 3)
    assert a["dq_shown_rows_without_bar_on_buy_days"] == 2


def test_midrank_percentile_edges():
    assert bs.midrank_percentile(np.array([1.0, 2.0, 3.0]), 2.0) == 0.5
    assert nan(bs.midrank_percentile(np.array([1.0, np.nan]), 1.0))


# ---------------------------------------------------------------------
# G. heuristics
# ---------------------------------------------------------------------


def test_round_lots_exclude_full_closing_sell(card):
    a = agent(card, "neutral-01")
    # eligible: 1000, 2000, 1000, 550 (the 1000-share AAA sell closes the position)
    assert a["n_orders_lot_eligible"] == 4
    assert (a["lot50_n"], a["lot100_n"], a["lot1000_n"]) == (4, 3, 3)
    assert a["lot100_share"] == pytest.approx(0.75)


def test_text_themes_and_says_versus_does(card):
    a = agent(card, "neutral-01")
    assert a["text_n_days"] == 8
    for theme in ("cost_basis", "round_price", "chasing_rise", "buying_dip", "familiar_large_cap",
                  "taking_profit", "not_chasing"):
        assert a[f"text_{theme}_days"] == 1, theme
        assert a[f"text_{theme}_share"] == pytest.approx(1 / 8)
    # the AAA buy says "不追高" while AAA rose 10% over the prior 5 days
    assert (a["says_notchase_buys_n"], a["says_notchase_rose5_n"], a["n_buys_r5"]) == (1, 1, 3)
    assert a["says_notchase_rose5_share"] == pytest.approx(1 / 3)


# ---------------------------------------------------------------------
# Robustness and data quality
# ---------------------------------------------------------------------


def test_agent_that_never_trades(card):
    a = agent(card, "retail-01")
    assert a["total_return"] == 0.0 and a["days_fully_cash"] == 10 and a["mean_stock_share"] == 0.0
    assert (a["n_buys"], a["n_sells"], a["traded_value_to_capital"], a["turnover_annual_oneway"]) == (0, 0, 0.0, 0.0)
    assert a["no_timing_return"] == 0.0 and a["timing_effect"] == 0.0
    for col in ("p_sell_gain", "p_sell_loss", "pgr", "plr", "attention_abs1d_pct_mean", "lot50_share",
                "buys_after_up_share", "prior5_buy_mean", "mean_hhi", "traded_stocks_bh_return",
                "top_stock_buy_share", "says_notchase_rose5_share", "turnover_annual_on_holdings"):
        assert nan(a[col]), col
    assert a["dq_reconciled_with_bank"] is True or a["dq_reconciled_with_bank"] == True  # noqa: E712


def test_data_quality_counts(card):
    a = agent(card, "neutral-01")
    assert (a["dq_n_calls"], a["dq_n_failed_calls"], a["dq_failed_only_days"]) == (9, 1, 1)
    assert a["dq_n_decision_days"] == 8
    assert a["dq_days_without_any_call"] == 0
    assert a["dq_decision_days_without_prompt"] == 1    # D4 missing from the prompt log
    assert a["dq_parsed_orders_not_in_bank"] == 0 and a["dq_bank_orders_not_in_parsed"] == 0
    q = card.run_quality
    assert card.agents["agent_id"].tolist() == ["neutral-01", "neutral-02", "retail-01"]
    assert q["bank_accounts_without_any_activity_excluded"] == 1   # demographic-01
    assert q["agents_without_bank_account"] == ["neutral-02"]
    assert q["agents_without_prompt_log"] == ["neutral-02"]
    assert q["n_backtest_days"] == 10 and q["call_status_counts"]["API_ERROR"] == 1
    n2 = agent(card, "neutral-02")
    assert n2["dq_has_bank_account"] == False and n2["dq_capital_source"] == "control_default"  # noqa: E712
    assert n2["total_return"] == 0.0


def test_outputs_are_written(card, tmp_path):
    paths = bs.write_outputs(card, tmp_path / "out")
    assert pd.read_csv(paths["agents"]).shape[0] == 3
    report = paths["report"].read_text(encoding="utf-8")
    assert "## Data quality" in report and "inference is not available" in report
    assert "descriptive text measures" in report


# ---------------------------------------------------------------------
# H. group level
# ---------------------------------------------------------------------


def test_degraded_single_pair_group_statistics(card):
    g = card.groups
    row = g[(g["kind"] == "paired_diff") & (g["subject"] == "retail - neutral") & (g["metric"] == "total_return")]
    assert len(row) == 1
    r = row.iloc[0]
    assert r["n"] == 1 and not r["inference_available"]
    assert r["estimate"] == pytest.approx(0.0 - (1_015_403 / CAPITAL - 1))
    assert nan(r["ci_low"]) and nan(r["p_value"])
    herd = g[(g["kind"] == "herding") & (g["subject"] == "neutral")].iloc[0]
    assert nan(herd["estimate"])                     # neutral-02 never trades: constant series


def test_paired_difference_with_known_answer():
    n = 8
    rows = []
    for i in range(1, n + 1):
        rows.append({"agent_id": f"neutral-{i:02d}", "group": "neutral", "agent_number": i,
                     "x": float(i), "y": float(i)})
        rows.append({"agent_id": f"retail-{i:02d}", "group": "retail", "agent_number": i,
                     "x": float(i) + 1.0, "y": float(i) + (1.0 if i % 2 else -1.0)})
    agents = pd.DataFrame(rows)
    g = bs.group_statistics(agents)
    x = g[(g["kind"] == "paired_diff") & (g["subject"] == "retail - neutral") & (g["metric"] == "x")].iloc[0]
    assert x["n"] == 8 and x["inference_available"]
    assert x["estimate"] == pytest.approx(1.0)
    assert (x["ci_low"], x["ci_high"]) == pytest.approx((1.0, 1.0))
    assert x["p_value"] == pytest.approx(2 / 2 ** 8)     # only all-plus and all-minus reach |mean| = 1
    y = g[(g["kind"] == "paired_diff") & (g["subject"] == "retail - neutral") & (g["metric"] == "y")].iloc[0]
    assert y["estimate"] == pytest.approx(0.0) and y["p_value"] == pytest.approx(1.0)
    m = g[(g["kind"] == "group_mean") & (g["subject"] == "retail") & (g["metric"] == "x")].iloc[0]
    assert m["estimate"] == pytest.approx(5.5) and 2.0 <= m["ci_low"] < 5.5 < m["ci_high"] <= 9.0
    pd.testing.assert_frame_equal(g, bs.group_statistics(agents))   # fixed seed: reproducible
    empty = g[(g["kind"] == "paired_diff") & (g["subject"] == "demographic - neutral")]
    assert (empty["n"] == 0).all() and empty["estimate"].isna().all()


def test_herding_correlation():
    idx = [1, 2, 3, 4, 5]
    a = pd.Series([1.0, -1.0, 0.0, 1.0, np.nan], index=idx)
    b = a.copy()
    c = -a
    est, n_def, n_undef = bs.herding_correlation({"a": a, "b": b, "c": c, "flat": pd.Series(0.0, index=idx)})
    assert est == pytest.approx((1.0 - 1.0 - 1.0) / 3)
    assert (n_def, n_undef) == (3, 3)


# ---------------------------------------------------------------------
# Corporate actions
# ---------------------------------------------------------------------
# One account (neutral-01, capital 10,000,000, zero fees) buys six stocks on
# D1 (filled on D2) and sells 501 DIV on D6 (filled on D7 at 95). The bank's
# ledger rows below are written as src/corporate_actions.c would write them.
CA_CAPITAL = 10_000_000
CA_CLOSES = {   # D1..D10, TWD
    "DIV": [100, 100, 100, 100, 95, 95, 95, 96, 96, 96],
    "LATE": [50, 50, 50, 50, 50, 48, 48, 48, 48, 48],
    "STK": [40, 40, 40, 36, 36, 36, 37, 37, 37, 37],
    "RED": [30, 30, 45, 45, 45, 45, 45, 45, 45, 45],
    "CNV": [20, 20, 20, 20],                         # stops trading after D4 (converted into TGT on D5)
    "TGT": [40] * 10,
    "UNH": [10] * 10,
}
CA_BUYS = {"DIV": (1001, 100), "LATE": (1000, 50), "STK": (1005, 40), "RED": (1000, 30), "CNV": (1000, 20),
           "UNH": (1000, 10)}
AFTER_PERIOD = 20250201
# market corporate_actions: (event, ticker, ex day, type, cash, stock ratio, exchange ratio, cash return, payment, target)
CA_EVENTS = [
    ("e-div", "DIV", 5, "cash_dividend", 5.5, None, None, None, D[8], None),
    ("e-late", "LATE", 6, "cash_dividend", 2.0, None, None, None, AFTER_PERIOD, None),
    ("e-stk", "STK", 4, "stock_dividend", None, 0.1, None, None, None, None),
    ("e-red", "RED", 3, "capital_reduction", None, None, 0.6, 4.0, D[9], None),
    ("e-cnv", "CNV", 5, "share_conversion", None, None, 0.5, None, None, "TGT"),
    ("e-unh", "UNH", 6, "stock_dividend", None, None, None, None, None, None),
]
# Hand-computed ledger rows (scaled money). Average costs: STK 402,000,000 / 1105 -> 363,801;
# RED (300,000,000 - 40,000,000) / 600 -> 433,333; TGT 200,000,000 / 500 = 400,000.
CA_LEDGER = [
    dict(event_id="e-div", ticker="DIV", action_type="cash_dividend", ex_date=D[5], status="APPLIED",
         shares_held=1001, shares_after=1001, average_cost_before=100 * S, average_cost_after=100 * S,
         cash_per_share_e12=int(5.5 * E12), cash_entitlement=5505 * S, payment_date=D[8],
         cash_credited=5505 * S, paid_on=D[8]),
    dict(event_id="e-late", ticker="LATE", action_type="cash_dividend", ex_date=D[6], status="APPLIED",
         shares_held=1000, shares_after=1000, average_cost_before=50 * S, average_cost_after=50 * S,
         cash_per_share_e12=2 * E12, cash_entitlement=2000 * S, payment_date=AFTER_PERIOD),
    dict(event_id="e-stk", ticker="STK", action_type="stock_dividend", ex_date=D[4], status="APPLIED",
         shares_held=1005, shares_after=1105, fractional_shares_dropped_e12=E12 // 2,
         average_cost_before=40 * S, average_cost_after=363_801),
    dict(event_id="e-red", ticker="RED", action_type="capital_reduction", ex_date=D[3], status="APPLIED",
         shares_held=1000, shares_after=600, average_cost_before=30 * S, average_cost_after=433_333,
         cash_per_share_e12=4 * E12, cash_entitlement=4000 * S, payment_date=D[9], cash_credited=4000 * S,
         paid_on=D[9]),
    dict(event_id="e-cnv", ticker="CNV", action_type="share_conversion", ex_date=D[5], status="APPLIED",
         shares_held=1000, shares_after=0, new_ticker="TGT", new_market="TWSE", new_shares=500,
         average_cost_before=20 * S, average_cost_after=400_000),
    dict(event_id="e-unh", ticker="UNH", action_type="stock_dividend", ex_date=D[6],
         status="UNHANDLED_MISSING_FIELD", needs_review=1, note="stock_dividend_ratio is empty",
         shares_held=1000, shares_after=1000, average_cost_before=10 * S, average_cost_after=10 * S),
]
CA_CASH = {1: 10_000_000, 2: 9_749_700, 3: 9_749_700, 4: 9_749_700, 5: 9_749_700, 6: 9_749_700,
           7: 9_797_295, 8: 9_802_800, 9: 9_806_800, 10: 9_806_800}
CA_RECEIVABLE = {1: 0, 2: 0, 3: 4000, 4: 4000, 5: 9505, 6: 11_505, 7: 11_505, 8: 6000, 9: 2000, 10: 2000}
CA_SHARES = {  # held at the close of D_n
    "DIV": {n: 1001 if n <= 6 else 500 for n in range(2, 11)},
    "LATE": {n: 1000 for n in range(2, 11)},
    "STK": {n: 1005 if n <= 3 else 1105 for n in range(2, 11)},
    "RED": {n: 1000 if n == 2 else 600 for n in range(2, 11)},
    "CNV": {n: 1000 for n in range(2, 5)},
    "TGT": {n: 500 for n in range(5, 11)},
    "UNH": {n: 1000 for n in range(2, 11)},
}
CA_FINAL_POSITIONS = [("DIV", 500, 100 * S), ("LATE", 1000, 50 * S), ("STK", 1105, 363_801),
                      ("RED", 600, 433_333), ("CNV", 0, 0), ("TGT", 500, 400_000), ("UNH", 1000, 10 * S)]


def ca_value(ticker: str, n: int) -> int:
    return CA_SHARES[ticker].get(n, 0) * (CA_CLOSES[ticker][n - 1] if n <= len(CA_CLOSES[ticker]) else 0)


def ca_equity(n: int) -> int:
    return CA_CASH[n] + CA_RECEIVABLE[n] + sum(ca_value(t, n) for t in CA_SHARES)


def build_ca_market(path: Path) -> None:
    con = sqlite3.connect(path)
    con.executescript("""
        CREATE TABLE market_daily_bars (ticker TEXT, market TEXT, trade_date INTEGER, close INTEGER,
            volume INTEGER, vwap INTEGER);
        CREATE TABLE trading_calendar (market TEXT, trade_date INTEGER, is_trading_day INTEGER);
        CREATE TABLE market_indices (index_code TEXT, market TEXT, trade_date INTEGER, close INTEGER);
        CREATE TABLE market_sqlite_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
    """)
    con.executemany("INSERT INTO market_sqlite_meta VALUES (?, ?)", [("start", _iso(DAYS[0])), ("end", _iso(DAYS[-1]))])
    con.executemany("INSERT INTO trading_calendar VALUES ('TWSE', ?, 1)", [(d,) for d in DAYS])
    for ticker, closes in CA_CLOSES.items():
        con.executemany("INSERT INTO market_daily_bars VALUES (?, 'TWSE', ?, ?, 1000, ?)",
                        [(ticker, d, c * S, c * S) for d, c in zip(DAYS, closes)])
    con.executemany("INSERT INTO market_indices VALUES ('TWSE:TAIEX', 'TWSE', ?, ?)",
                    [(D[1], 1000 * S), (D[10], 1100 * S)])
    create_event_table(con)
    e12 = lambda v: None if v is None else int(round(v * E12))   # noqa: E731
    for ev, ticker, n, kind, cash, stock, exch, ret, pay, target in CA_EVENTS:
        con.execute("INSERT INTO corporate_actions VALUES (?, 'TWSE', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'NTD')",
                    (ev, ticker, D[n], kind, e12(cash), e12(stock), e12(exch), e12(ret), pay,
                     "TWSE" if target else None, target))
    con.commit()
    con.close()


def build_ca_run(run_dir: Path, tamper: Optional[dict] = None) -> None:
    run_dir.mkdir()
    bank = sqlite3.connect(run_dir / "bank.sqlite")
    bank.executescript("""
        CREATE TABLE accounts (account_id TEXT PRIMARY KEY, cash_balance INTEGER);
        CREATE TABLE positions (account_id TEXT, ticker TEXT, market TEXT, shares INTEGER, average_cost INTEGER);
        CREATE TABLE orders (order_id INTEGER PRIMARY KEY, account_id TEXT, ticker TEXT, market TEXT, side TEXT,
            shares INTEGER, trade_date INTEGER, settlement_date INTEGER, status TEXT);
        CREATE TABLE trades (trade_id INTEGER PRIMARY KEY, order_id INTEGER, account_id TEXT, ticker TEXT,
            market TEXT, side TEXT, shares INTEGER, execution_price INTEGER, gross_amount INTEGER,
            commission INTEGER, tax INTEGER, net_cash_delta INTEGER, settlement_date INTEGER);
    """)
    create_ledger_table(bank)
    bank.execute("INSERT INTO accounts VALUES ('neutral-01', ?)", (CA_CASH[10] * S,))
    bank.executemany("INSERT INTO positions VALUES ('neutral-01', ?, 'TWSE', ?, ?)", CA_FINAL_POSITIONS)
    fills = [(1, t, "BUY", sh, p) for t, (sh, p) in CA_BUYS.items()] + [(6, "DIV", "SELL", 501, 95)]
    for i, (n, ticker, side, shares, price) in enumerate(fills, start=1):
        gross = shares * price * S
        bank.execute("INSERT INTO orders VALUES (?, 'neutral-01', ?, 'TWSE', ?, ?, ?, ?, 'FILLED')",
                     (i, ticker, side, shares, D[n], D[n + 1]))
        bank.execute("INSERT INTO trades VALUES (?, ?, 'neutral-01', ?, 'TWSE', ?, ?, ?, ?, 0, 0, ?, ?)",
                     (i, i, ticker, side, shares, price * S, gross, -gross if side == "BUY" else gross, D[n + 1]))
    for row in CA_LEDGER:
        r = dict(account_id="neutral-01", market="TWSE", applied_on=row["ex_date"], needs_review=0, note=None,
                 new_ticker=None, new_market=None, new_shares=0, fractional_shares_dropped_e12=0,
                 cash_per_share_e12=0, cash_entitlement=0, payment_date=None, cash_credited=0, paid_on=None)
        r.update(row)
        r["cost_basis_before"] = r["shares_held"] * r["average_cost_before"]
        target_shares = r["new_shares"] if r["new_ticker"] else r["shares_after"]
        r["cost_basis_after"] = target_shares * r["average_cost_after"]
        if tamper and tamper["event_id"] == r["event_id"]:
            r.update(tamper["fields"])
        cols = list(r)
        bank.execute(f"INSERT INTO corporate_action_ledger ({', '.join(cols)}) VALUES ({', '.join('?' * len(cols))})",
                     [r[c] for c in cols])
    bank.commit()
    bank.close()

    exp = sqlite3.connect(run_dir / "experiment_log.sqlite")
    exp.execute("CREATE TABLE experiment_log (id INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT, date TEXT, "
                "status TEXT, parsed_response TEXT)")
    for n in range(1, 10):
        orders = [{"market": "TWSE", "ticker": t, "action": side, "shares": sh, "reason": ""}
                  for (day, t, side, sh, _p) in fills if day == n]
        exp.execute("INSERT INTO experiment_log (agent_id, date, status, parsed_response) VALUES "
                    "('neutral-01', ?, 'OK', ?)", (_iso(D[n]), json.dumps({"orders": orders, "hold_reason": "x"})))
    exp.commit()
    exp.close()
    st = sqlite3.connect(run_dir / "backtest_state.sqlite")
    st.execute("CREATE TABLE backtest_initial_capital (experiment_id TEXT, agent_id TEXT, "
               "initial_capital_scaled INTEGER)")
    st.execute("INSERT INTO backtest_initial_capital VALUES ('x', 'neutral-01', ?)", (CA_CAPITAL * S,))
    st.commit()
    st.close()


@pytest.fixture(scope="module")
def ca_market(tmp_path_factory) -> Path:
    path = tmp_path_factory.mktemp("camarket") / "market.sqlite"
    build_ca_market(path)
    return path


@pytest.fixture(scope="module")
def ca_card(tmp_path_factory, ca_market):
    run_dir = tmp_path_factory.mktemp("caruns") / "run"
    build_ca_run(run_dir)
    return bs.compute_scorecard(run_dir, ca_market, capital_csv=None)


def test_ca_book_cash_receivable_shares_and_equity(ca_card):
    r = ca_card.results["neutral-01"]
    daily = r.daily.set_index("day")
    for n in range(1, 11):
        assert daily.at[D[n], "cash"] == CA_CASH[n] * S, n
        assert daily.at[D[n], "receivable"] == CA_RECEIVABLE[n] * S, n
        assert daily.at[D[n], "equity"] == ca_equity(n) * S, n
    hold = r.position_days.set_index(["day", "ticker"])
    for ticker, by_day in CA_SHARES.items():
        for n, shares in by_day.items():
            if n <= 9:                                # position-days are decision days D1..D9
                assert hold.at[(D[n], ticker), "shares"] == shares, (ticker, n)
    assert hold.at[(D[4], "STK"), "avg_cost"] == 363_801          # stock dividend: cost carried over
    assert hold.at[(D[3], "RED"), "avg_cost"] == 433_333          # capital reduction: cost minus cash returned
    assert hold.at[(D[5], "TGT"), "avg_cost"] == 400_000          # conversion: cost moved to the new ticker
    assert hold.at[(D[6], "UNH"), "shares"] == 1000                # unhandled: untouched
    a = agent(ca_card, "neutral-01")
    assert a["total_return"] == pytest.approx(ca_equity(10) / CA_CAPITAL - 1, rel=1e-12)
    assert a["mean_stock_share"] == pytest.approx(
        np.mean([sum(ca_value(t, n) for t in CA_SHARES) / ca_equity(n) for n in range(1, 11)]), rel=1e-12)
    assert (a["dividends_entitled_twd"], a["dividends_received_twd"], a["dividends_receivable_twd"]) == \
        (7505, 5505, 2000)                        # LATE pays after the period: still receivable
    assert (a["capital_returned_twd"], a["capital_return_receivable_twd"], a["receivable_end_twd"]) == (4000, 0, 2000)
    assert a["dq_reconciled_with_bank"] == True and a["returns_basis"] == "total"  # noqa: E712
    assert (a["dq_ca_ledger_rows"], a["dq_ca_rows_not_applied"], a["dq_ca_rows_needs_review"]) == (6, 1, 1)


def test_ca_two_gain_loss_versions(ca_card):
    pdays = ca_card.results["neutral-01"].position_days.set_index(["day", "ticker"])
    # DIV after the ex-date: price 95 < cost 100, but 1001 x (-5) + 5,505 = +500 with the dividend
    assert [pdays.at[(D[n], "DIV"), "state"] for n in (4, 5, 6)] == ["flat", "loss", "loss"]
    assert [pdays.at[(D[n], "DIV"), "state_div"] for n in (4, 5, 6)] == ["flat", "gain", "gain"]
    # after selling 501 the pool is 5,505 x 500/1001: 500 x (-5) + 2,749.75 > 0
    assert pdays.at[(D[7], "DIV"), "div_pool"] == pytest.approx(5505 * S * 500 / 1001)
    assert pdays.at[(D[7], "DIV"), "state_div"] == "gain"
    # LATE: the 2 TWD price drop is exactly offset by the 2 TWD dividend
    assert pdays.at[(D[6], "LATE"), "state"] == "loss" and pdays.at[(D[6], "LATE"), "state_div"] == "flat"
    a = agent(ca_card, "neutral-01")
    # headline: gains = STK D7-9 + RED D3-9; losses = DIV D5-9 + LATE D6-9 + STK D4-6; the DIV sell is at a loss
    assert (a["gain_days"], a["loss_days"], a["flat_days"]) == (10, 12, 26)
    assert (a["gain_sell_days"], a["loss_sell_days"]) == (0, 1)
    # dividend-inclusive: DIV D5-9 become gains, LATE becomes flat, and the sell is at a gain
    assert (a["gain_days_div"], a["loss_days_div"], a["flat_days_div"]) == (15, 3, 30)
    assert (a["gain_sell_days_div"], a["loss_sell_days_div"]) == (1, 0)
    assert a["n_position_days_state_differs"] == 9
    assert (a["odean_rl"], a["odean_rg_div"]) == (1, 1)


def test_total_return_index_known_series():
    dates = np.array(DAYS, dtype=np.int64)
    closes = np.array(CA_CLOSES["DIV"], dtype=np.int64) * S
    ev = pd.DataFrame([{"event_id": "e", "market": "TWSE", "ticker": "DIV", "ex_date": D[5],
                        "action_type": "cash_dividend", "cash_dividend_e12": int(5.5 * E12),
                        "stock_dividend_ratio_e12": None, "share_exchange_ratio_e12": None,
                        "cash_return_per_share_e12": None, "currency": "NTD"}])
    tr, notes = bs.total_return_index(dates, closes, ev)
    expect = np.array([100, 100, 100, 100, 100.5, 100.5, 100.5, 100.5 * 96 / 95, 100.5 * 96 / 95,
                       100.5 * 96 / 95]) * S
    assert tr == pytest.approx(expect, rel=1e-12) and notes == []
    stk = ev.assign(action_type="stock_dividend", cash_dividend_e12=None, stock_dividend_ratio_e12=E12 // 10,
                    ex_date=D[4])
    tr, _ = bs.total_return_index(dates, np.array(CA_CLOSES["STK"], dtype=np.int64) * S, stk)
    assert tr[-1] / tr[0] == pytest.approx(1.1 * 36 / 40 * 37 / 36, rel=1e-12)
    assert bs.total_return_index(dates, closes, ev.iloc[0:0]) == (None, [])


def test_ca_benchmark_uses_total_returns_and_flags_approximations(ca_card, ca_market, tmp_path, monkeypatch):
    a = agent(ca_card, "neutral-01")
    r_tr = {"DIV": 1.005 * 96 / 95 - 1, "LATE": 0.0, "STK": 1.1 * 36 / 40 * 37 / 36 - 1, "RED": 31 / 30 - 1,
            "CNV": 0.0, "TGT": 0.0, "UNH": 0.0}
    w = {t: np.mean([ca_value(t, n) / ca_equity(n) for n in range(1, 11)]) for t in CA_SHARES}
    assert a["no_timing_return"] == pytest.approx(sum(w[t] * r_tr[t] for t in w), rel=1e-12)
    assert a["benchmark_approximate"] == True and a["benchmark_approx_tickers"] == "CNV,UNH"  # noqa: E712
    q = ca_card.run_quality
    assert q["ca_ledger_rows_by_status"] == {"APPLIED": 5, "UNHANDLED_MISSING_FIELD": 1}
    assert len(q["ca_ledger_needs_review"]) == 1 and "TWSE:UNH" in q["ca_ledger_needs_review"][0]
    assert any("CNV share_conversion" in s for s in q["total_return_events_not_adjusted"])
    report = bs.render_report(ca_card)
    assert "TAIEX is a price index" in report and "UNHANDLED_MISSING_FIELD" in report
    # forward returns from the fill: (close_i / price) x (tr_j / tr_i) - 1, horizon 4 from the D2 fills
    monkeypatch.setattr(bs, "FUTURE_HORIZON", 4)
    run_dir = tmp_path / "run"
    build_ca_run(run_dir)
    f = agent(bs.compute_scorecard(run_dir, ca_market, capital_csv=None), "neutral-01")
    assert f["fut4_after_buy_mean"] == pytest.approx(np.mean([0.005, 0.0, 39.6 / 40 - 1, 31 / 30 - 1, 0.0]))
    assert f["n_fut4_buy"] == 5                      # CNV has no bar four days after D2


@pytest.mark.parametrize("tamper, match", [
    ({"event_id": "e-div", "fields": {"cash_entitlement": 5506 * S}}, "receivable"),
    ({"event_id": "e-stk", "fields": {"shares_after": 1106}}, "average_cost_after"),
    ({"event_id": "e-red", "fields": {"shares_held": 999}}, "bank held"),
    ({"event_id": "e-unh", "fields": {"shares_after": 1100}}, "changes the position"),
    ({"event_id": "e-red", "fields": {"cash_credited": 3000 * S}}, "cash"),
])
def test_ca_tampered_ledger_fails_reconciliation(tmp_path, ca_market, tamper, match):
    run_dir = tmp_path / "run"
    build_ca_run(run_dir, tamper=tamper)
    with pytest.raises(bs.ReconstructionMismatch, match=match):
        bs.compute_scorecard(run_dir, ca_market, capital_csv=None)


def test_empty_ledger_gives_identical_numbers(card, tmp_path):
    """A bank that books corporate actions but has none to book, and a
    market DB whose only event is on an untraded stock, must reproduce the
    legacy scorecard exactly (only returns_basis says 'total')."""
    mkt = tmp_path / "market.sqlite"
    build_market(mkt, with_events_table=True)
    run_dir = tmp_path / "run"
    build_run(run_dir, with_ledger_table=True)
    new = bs.compute_scorecard(run_dir, mkt, capital_csv=None).agents
    old = card.agents
    assert set(new["returns_basis"]) == {"total"} and set(old["returns_basis"]) == {"price"}
    pd.testing.assert_frame_equal(new.drop(columns="returns_basis"), old.drop(columns="returns_basis"))


# ---------------------------------------------------------------------
# Partial runs
# ---------------------------------------------------------------------


def test_analysis_period_end():
    assert bs.analysis_period_end([D[1], D[9], D[3]], DAYS) == D[10]     # the day after the last call
    assert bs.analysis_period_end([D[10]], DAYS) == D[10]                # capped at the calendar end
    assert bs.analysis_period_end([D[3]], DAYS) == D[4]
    assert bs.analysis_period_end([], DAYS) == D[10]                     # no call: whole calendar
    assert bs.analysis_period_end([20240101, 20260101], DAYS) == D[10]   # calls outside the calendar do not count


def test_partial_run_stops_the_day_after_the_last_call(card, tmp_path):
    """The calendar runs five trading days past the run, and prices jump on
    those days. The last call is on D9, so the period must still end on
    D10 and every number must equal the run on the ten-day calendar."""
    mkt = tmp_path / "market.sqlite"
    build_market(mkt, calendar_runs_past_d10=True)
    run_dir = tmp_path / "run"
    build_run(run_dir)
    part = bs.compute_scorecard(run_dir, mkt, capital_csv=None)
    q = part.run_quality
    assert (q["backtest_end"], q["n_backtest_days"], q["first_last_backtest_day"]) == (D[10], 10, f"{D[1]}..{D[10]}")
    assert (q["calendar_end"], q["n_calendar_days_after_run_end_excluded"]) == (LATER[-1], 5)
    assert card.run_quality["n_calendar_days_after_run_end_excluded"] == 0
    pd.testing.assert_frame_equal(part.agents, card.agents)
    pd.testing.assert_frame_equal(part.groups, card.groups)
    assert part.results["neutral-01"].daily["day"].max() == D[10]
    assert "PARTIAL RUN" in bs.render_report(part) and "PARTIAL RUN" not in bs.render_report(card)
