"""Tests for sinopac/experiment/daily_accounts.py on a hand-computed bank."""

import datetime as dt
import sqlite3
import sys
from pathlib import Path

import pytest


from sinopac.experiment import daily_accounts as da  # noqa: E402

S = da.MONEY_SCALE
AGENT = "retail-01"


def _bank() -> sqlite3.Connection:
    """One agent, NT$100,000. Buys 100 shares, gets a NT$1 cash dividend and a
    10% stock dividend, then sells 60 shares on the day the dividend is paid."""
    con = sqlite3.connect(":memory:")
    con.row_factory = sqlite3.Row
    con.executescript(
        """
        create table accounts (account_id text, cash_balance integer, realized_pnl integer);
        create table positions (account_id text, ticker text, market text, shares integer, average_cost integer);
        create table orders (account_id text, trade_date integer);
        create table trades (trade_id integer, account_id text, ticker text, market text, side text,
            shares integer, gross_amount integer, commission integer, tax integer,
            net_cash_delta integer, realized_pnl_delta integer, settlement_date integer);
        create table corporate_action_ledger (account_id text, ticker text, market text, ex_date integer,
            applied_on integer, created_at integer, shares_held integer, shares_after integer,
            new_ticker text, new_market text, new_shares integer, average_cost_after integer,
            cash_entitlement integer, cash_credited integer, paid_on integer);
        create table market_daily_bars (ticker text, market text, trade_date integer, close integer);
        """
    )
    con.executemany("insert into orders values (?, ?)", [(AGENT, 20260105), (AGENT, 20260108)])
    con.executemany(
        "insert into trades values (?,?,?,?,?,?,?,?,?,?,?,?)",
        [
            (1, AGENT, "1101", "TWSE", "BUY", 100, 5000 * S, 7 * S, 0, -5007 * S, 0, 20260106),
            # 110 shares at 45.5182 after the stock dividend; sell 60 at 55, fee 4, tax 9.
            (2, AGENT, "1101", "TWSE", "SELL", 60, 3300 * S, 4 * S, 9 * S, 3287 * S,
             3287 * S - 60 * 455182, 20260109),
        ],
    )
    con.executemany(
        "insert into corporate_action_ledger values (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        [
            (AGENT, "1101", "TWSE", 20260107, 20260107, 1, 100, 100, None, None, 0, 500700, 100 * S, 100 * S, 20260109),
            (AGENT, "1101", "TWSE", 20260108, 20260108, 2, 100, 110, None, None, 0, 455182, 0, 0, None),
        ],
    )
    con.executemany(
        "insert into market_daily_bars values ('1101', 'TWSE', ?, ?)",
        [(20260105, 49 * S), (20260106, 51 * S), (20260107, 50 * S), (20260108, None), (20260109, 56 * S)],
    )
    con.execute("insert into accounts values (?, ?, ?)", (AGENT, 98380 * S, 3287 * S - 60 * 455182))
    con.execute("insert into positions values (?, '1101', 'TWSE', 50, 455182)", (AGENT,))
    return con


def _by_date(rows):
    return {r["date"]: r for r in rows}


@pytest.mark.parametrize("announced", [20260107, 20260108, None])
def test_final_dividend_is_not_visible_before_announcement_or_payment(announced):
    bank = _bank()
    bank.execute("ALTER TABLE corporate_action_ledger ADD COLUMN indicative_cash_entitlement INTEGER")
    bank.execute("ALTER TABLE corporate_action_ledger ADD COLUMN final_amount_announced_date INTEGER")
    bank.execute("UPDATE corporate_action_ledger SET indicative_cash_entitlement=?, final_amount_announced_date=? WHERE cash_entitlement>0", (90*S, announced))
    result = da.rebuild(bank, {AGENT: 100_000*S})
    days = _by_date(result.account_rows)
    assert days[dt.date(2026, 1, 7)]["receivable_twd"] == 90
    assert days[dt.date(2026, 1, 8)]["receivable_twd"] == (100 if announced == 20260107 else 90)
    assert days[dt.date(2026, 1, 9)]["receivable_twd"] == 0
    assert days[dt.date(2026, 1, 9)]["dividend_cash_twd"] == 100
    assert da.check_against_bank(bank, result)["cash_mismatches"] == []


def test_daily_values_follow_trades_dividends_and_stock_dividends():
    result = da.rebuild(_bank(), {AGENT: 100_000 * S})
    days = _by_date(result.account_rows)
    assert sorted(days) == [dt.date(2026, 1, d) for d in (5, 6, 7, 8, 9)]

    start = days[dt.date(2026, 1, 5)]
    assert (start["cash_twd"], start["holdings_value_twd"], start["account_value_twd"]) == (100_000, 0, 100_000)

    bought = days[dt.date(2026, 1, 6)]
    assert bought["cash_twd"] == 94_993
    assert bought["holdings_value_twd"] == 5_100
    assert bought["buy_amount_twd"] == 5_000 and bought["commission_twd"] == 7 and bought["n_buys"] == 1

    ex_day = days[dt.date(2026, 1, 7)]
    assert ex_day["receivable_twd"] == 100 and ex_day["dividend_entitled_twd"] == 100
    assert ex_day["account_value_twd"] == 94_993 + 100 + 5_000

    # No close on the 8th: 110 shares are valued at the 7th's close.
    stock_div = days[dt.date(2026, 1, 8)]
    assert stock_div["holdings_value_twd"] == 110 * 50
    position = [r for r in result.position_rows if r["date"] == dt.date(2026, 1, 8)][0]
    assert position["shares"] == 110 and position["close_date"] == dt.date(2026, 1, 7)
    assert position["average_cost_twd"] == pytest.approx(45.5182)

    last = days[dt.date(2026, 1, 9)]
    assert last["cash_twd"] == 98_380 and last["receivable_twd"] == 0 and last["dividend_cash_twd"] == 100
    assert last["holdings_value_twd"] == 50 * 56
    assert last["sell_amount_twd"] == 3_300 and last["tax_twd"] == 9 and last["n_sells"] == 1
    assert last["realized_pnl_cum_twd"] == pytest.approx(3287 - 60 * 45.5182)


def test_end_state_matches_the_bank():
    bank = _bank()
    report = da.check_against_bank(bank, da.rebuild(bank, {AGENT: 100_000 * S}))
    assert report["cash_mismatches"] == [] and report["realized_mismatches"] == []
    assert report["share_mismatches"] == [] and report["held_mismatches"] == []
    assert report["negative_cash"] == [] and report["max_average_cost_diff_twd"] == 0


def test_wrong_starting_capital_is_caught():
    bank = _bank()
    report = da.check_against_bank(bank, da.rebuild(bank, {AGENT: 100_001 * S}))
    assert len(report["cash_mismatches"]) == 1


def test_share_count_drift_before_a_corporate_action_is_reported():
    bank = _bank()
    bank.execute("update corporate_action_ledger set shares_held = 90 where ex_date = 20260107")
    assert len(da.rebuild(bank, {AGENT: 100_000 * S}).held_mismatches) == 1


def test_missing_capital_is_an_error():
    with pytest.raises(ValueError, match="no starting capital"):
        da.rebuild(_bank(), {})


def test_parse_snapshot_reads_whole_dollar_figures():
    text = (
        "## Your account\n\n"
        "Cash: NT$520,713\n"
        "Stock holdings at today's close: NT$231,250\n"
        "Dividends and capital returns owed to you, not yet paid: NT$1,250\n"
        "Total account value (cash, stock holdings and the amount owed to you): NT$753,213 (+7.42% since the start)\n"
    )
    assert da.parse_snapshot(text) == {"cash": 520_713, "holdings": 231_250, "receivable": 1_250, "total": 753_213}
    assert da.parse_snapshot("Cash: NT$10\nTotal account value: NT$10 (+0.00%)\n")["receivable"] is None


def test_tables_round_trip(tmp_path):
    result = da.rebuild(_bank(), {AGENT: 100_000 * S})
    accounts_path, positions_path = da.write_tables(result, tmp_path, "unit")
    import pyarrow.parquet as pq

    assert pq.read_table(accounts_path).num_rows == 5
    assert pq.read_table(positions_path).num_rows == 4
