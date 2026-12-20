"""
daily_accounts.py
=================

Rebuild every agent's end-of-day account from a finished backtest run.

The bank keeps only the *current* state of each account (`accounts`,
`positions`), so a finished run has no daily history to read. This module
replays the run's own records -- `trades` and `corporate_action_ledger` in
`bank.sqlite` -- day by day and writes two tables:

`<name>_daily_accounts.parquet` -- one row per (date, agent):
    date                   date     trading day T
    agent_id               str
    group                  str      neutral / demographic / retail
    initial_capital_twd    float
    cash_twd               float    cash after T's settlements
    receivable_twd         float    dividends / capital returns owed, not yet paid
    holdings_value_twd     float    shares x latest close on or before T
    account_value_twd      float    cash + receivable + holdings
    n_positions            int
    buy_amount_twd         float    gross amount of buys filled on T
    sell_amount_twd        float    gross amount of sells filled on T
    commission_twd         float    commission on T's fills
    tax_twd                float    transaction tax on T's fills
    net_trade_cash_twd     float    signed cash change from T's fills
    n_buys, n_sells        int      fills on T
    dividend_entitled_twd  float    newly visible entitlement plus announced revisions on T
    dividend_cash_twd      float    cash credited on T
    realized_pnl_cum_twd   float    cumulative realized P&L through T

`<name>_daily_positions.parquet` -- one row per (date, agent, ticker) held
at the end of T:
    date, agent_id, ticker, market, shares, average_cost_twd,
    close_twd, close_date (the day the close is from), market_value_twd

Day order follows the bank: corporate actions and due payments first, then
the fills whose `settlement_date` is T (orders placed on T-1, filled at T's
VWAP). Holdings are valued at the latest close on or before T, the same
rule the agents' daily snapshot uses.

Checks
------
The replay is checked against the run's own records and the script exits
non-zero when an exact check fails:

1. final cash            == accounts.cash_balance          (exact)
2. final realized P&L    == accounts.realized_pnl          (exact)
3. final share counts    == positions.shares               (exact)
4. shares before each corporate action == ledger.shares_held (exact)
5. with `backtest_state.sqlite`: cash, holdings and total on every day
   against the snapshot the agent was shown that day (within NT$1, the
   snapshot prints whole dollars).

All arithmetic is on the bank's scaled integers (MONEY_SCALE = 10,000);
floats appear only when the output tables are written.

Usage
-----
    python -m sinopac.experiment.daily_accounts \
        --run-dir data/api_luna_high --out-dir data/run_records

Starting capital comes from the run's `backtest_state.sqlite`
(`backtest_initial_capital`), or from `--capital-table` when that file is
absent. It is never derived from the final balances, so check 1 is a real
check.
"""

from __future__ import annotations

import argparse
import bisect
import datetime as dt
import re
import sqlite3
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

MONEY_SCALE = 10_000

_SNAPSHOT_PATTERNS = {
    "cash": re.compile(r"^Cash: NT\$([\d,]+)", re.M),
    "holdings": re.compile(r"^Stock holdings at today's close: NT\$([\d,]+)", re.M),
    "receivable": re.compile(r"^Dividends and capital returns owed to you, not yet paid: NT\$([\d,]+)", re.M),
    "total": re.compile(r"^Total account value[^:\n]*: NT\$([\d,]+)", re.M),
}


def _to_date(yyyymmdd: int) -> dt.date:
    return dt.date(yyyymmdd // 10000, yyyymmdd // 100 % 100, yyyymmdd % 100)


def _round_half_away(numerator: int, denominator: int) -> int:
    """numerator / denominator rounded half away from zero (bank convention)."""
    sign = -1 if (numerator < 0) != (denominator < 0) else 1
    n, d = abs(numerator), abs(denominator)
    return sign * ((2 * n + d) // (2 * d))


@dataclass
class Position:
    shares: int = 0
    average_cost: int = 0  # scaled, per share


@dataclass
class Account:
    cash: int
    initial_capital: int
    receivable: int = 0
    realized: int = 0
    positions: dict = field(default_factory=dict)  # (ticker, market) -> Position


@dataclass
class RebuildResult:
    account_rows: list
    position_rows: list
    accounts: dict
    dates: list
    held_mismatches: list
    negative_cash: list


def _connect_readonly(path: Path) -> sqlite3.Connection:
    con = sqlite3.connect(f"file:{path}?mode=ro", uri=True)
    con.row_factory = sqlite3.Row
    return con


def load_initial_capital(state: sqlite3.Connection) -> dict:
    """Starting cash per agent (scaled) as the run recorded it in
    `backtest_state.sqlite`."""
    return {
        r["agent_id"]: r["initial_capital_scaled"]
        for r in state.execute("select agent_id, initial_capital_scaled from backtest_initial_capital")
    }


def load_initial_capital_csv(path: Path) -> dict:
    """Starting cash per agent (scaled) from a capital table such as
    `config/agent_capital.csv` (columns: agent_id, initial_capital_twd)."""
    import csv

    with open(path, encoding="utf-8-sig", newline="") as fh:
        return {r["agent_id"]: int(r["initial_capital_twd"]) * MONEY_SCALE for r in csv.DictReader(fh)}


def rebuild(bank: sqlite3.Connection, initial_capital: dict) -> RebuildResult:
    """Replay trades and corporate actions day by day. `initial_capital` maps
    agent -> scaled starting cash, taken from a source independent of the
    bank's final balances so that the end-state checks mean something."""
    agents = [r[0] for r in bank.execute("select distinct account_id from orders order by 1")]
    if not agents:
        raise ValueError("the bank has no orders: nothing to rebuild")
    missing = [a for a in agents if a not in initial_capital]
    if missing:
        raise ValueError(f"no starting capital for {len(missing)} agents, e.g. {missing[:3]}")

    first_fill, last_fill = bank.execute(
        "select min(settlement_date), max(settlement_date) from trades"
    ).fetchone()
    first_order = bank.execute("select min(trade_date) from orders").fetchone()[0]
    start = min(first_order, first_fill)
    dates = [
        r[0]
        for r in bank.execute(
            "select distinct trade_date from market_daily_bars where trade_date between ? and ? order by 1",
            (start, last_fill),
        )
    ]

    trades_by_day = defaultdict(list)
    for r in bank.execute("select * from trades order by settlement_date, trade_id"):
        trades_by_day[r["settlement_date"]].append(r)
    actions_by_day = defaultdict(list)
    payments_by_day = defaultdict(list)
    revisions_by_day = defaultdict(list)
    visible_entitlements = {}
    for r in bank.execute("select * from corporate_action_ledger order by ex_date, created_at"):
        actions_by_day[r["applied_on"]].append(r)
        # Match corporate_actions.c:list_rows(agent_view=true): the final
        # amount becomes visible strictly AFTER announcement, or on payment.
        if "indicative_cash_entitlement" in r.keys() and r["indicative_cash_entitlement"] is not None:
            announced = r["final_amount_announced_date"]
            release = next((d for d in dates if d >= r["applied_on"] and
                            ((announced and d > announced) or (r["paid_on"] and d >= r["paid_on"]))), None)
            if release != r["applied_on"]:
                visible_entitlements[tuple(r)] = r["indicative_cash_entitlement"]
                if release is not None:
                    revisions_by_day[release].append((r["account_id"], r["cash_entitlement"] - r["indicative_cash_entitlement"]))
        if r["paid_on"] is not None and r["cash_credited"]:
            payments_by_day[r["paid_on"]].append(r)

    held = set()
    for rows in trades_by_day.values():
        held.update((r["ticker"], r["market"]) for r in rows)
    for rows in actions_by_day.values():
        held.update((r["new_ticker"], r["new_market"]) for r in rows if r["new_ticker"])
    closes = {}
    for ticker, market in held:
        series = bank.execute(
            "select trade_date, close from market_daily_bars "
            "where ticker = ? and market = ? and close is not null and trade_date <= ? order by 1",
            (ticker, market, dates[-1]),
        ).fetchall()
        closes[(ticker, market)] = ([s[0] for s in series], [s[1] for s in series])

    def latest_close(key, day):
        days, values = closes[key]
        i = bisect.bisect_right(days, day) - 1
        if i < 0:
            raise ValueError(f"no close for {key} on or before {day}")
        return days[i], values[i]

    accounts = {a: Account(cash=initial_capital[a], initial_capital=initial_capital[a]) for a in agents}
    account_rows, position_rows, held_mismatches, negative_cash = [], [], [], []

    for day in dates:
        flows = defaultdict(lambda: defaultdict(int))

        for r in actions_by_day.get(day, ()):
            acct = accounts[r["account_id"]]
            key = (r["ticker"], r["market"])
            pos = acct.positions.setdefault(key, Position())
            if pos.shares != r["shares_held"]:
                held_mismatches.append((day, r["account_id"], r["ticker"], pos.shares, r["shares_held"]))
            pos.shares = r["shares_after"]
            pos.average_cost = r["average_cost_after"] if r["shares_after"] else 0
            if r["new_ticker"] and r["new_shares"]:
                new = acct.positions.setdefault((r["new_ticker"], r["new_market"]), Position())
                new.shares += r["new_shares"]
                new.average_cost = r["average_cost_after"]
            if pos.shares == 0:
                del acct.positions[key]
            entitlement = visible_entitlements.get(tuple(r), r["cash_entitlement"])
            acct.receivable += entitlement
            flows[r["account_id"]]["dividend_entitled"] += entitlement

        for agent, adjustment in revisions_by_day.get(day, ()):
            accounts[agent].receivable += adjustment
            flows[agent]["dividend_entitled"] += adjustment

        for r in payments_by_day.get(day, ()):
            acct = accounts[r["account_id"]]
            acct.cash += r["cash_credited"]
            acct.receivable -= r["cash_credited"]
            flows[r["account_id"]]["dividend_cash"] += r["cash_credited"]

        for r in trades_by_day.get(day, ()):
            acct = accounts[r["account_id"]]
            key = (r["ticker"], r["market"])
            pos = acct.positions.setdefault(key, Position())
            f = flows[r["account_id"]]
            if r["side"] == "BUY":
                total_cost = pos.average_cost * pos.shares + r["gross_amount"] + r["commission"]
                pos.shares += r["shares"]
                pos.average_cost = _round_half_away(total_cost, pos.shares)
                f["buy_amount"] += r["gross_amount"]
                f["n_buys"] += 1
            else:
                pos.shares -= r["shares"]
                if pos.shares == 0:
                    del acct.positions[key]
                f["sell_amount"] += r["gross_amount"]
                f["n_sells"] += 1
            acct.cash += r["net_cash_delta"]
            acct.realized += r["realized_pnl_delta"]
            f["commission"] += r["commission"]
            f["tax"] += r["tax"]
            f["net_trade_cash"] += r["net_cash_delta"]

        date = _to_date(day)
        for agent in agents:
            acct = accounts[agent]
            if acct.cash < 0:
                negative_cash.append((day, agent, acct.cash))
            holdings = 0
            for (ticker, market), pos in sorted(acct.positions.items()):
                close_day, close = latest_close((ticker, market), day)
                value = pos.shares * close
                holdings += value
                position_rows.append(
                    {
                        "date": date,
                        "agent_id": agent,
                        "ticker": ticker,
                        "market": market,
                        "shares": pos.shares,
                        "average_cost_twd": pos.average_cost / MONEY_SCALE,
                        "close_twd": close / MONEY_SCALE,
                        "close_date": _to_date(close_day),
                        "market_value_twd": value / MONEY_SCALE,
                    }
                )
            f = flows.get(agent, {})
            account_rows.append(
                {
                    "date": date,
                    "agent_id": agent,
                    "group": agent.rsplit("-", 1)[0],
                    "initial_capital_twd": acct.initial_capital / MONEY_SCALE,
                    "cash_twd": acct.cash / MONEY_SCALE,
                    "receivable_twd": acct.receivable / MONEY_SCALE,
                    "holdings_value_twd": holdings / MONEY_SCALE,
                    "account_value_twd": (acct.cash + acct.receivable + holdings) / MONEY_SCALE,
                    "n_positions": len(acct.positions),
                    "buy_amount_twd": f.get("buy_amount", 0) / MONEY_SCALE,
                    "sell_amount_twd": f.get("sell_amount", 0) / MONEY_SCALE,
                    "commission_twd": f.get("commission", 0) / MONEY_SCALE,
                    "tax_twd": f.get("tax", 0) / MONEY_SCALE,
                    "net_trade_cash_twd": f.get("net_trade_cash", 0) / MONEY_SCALE,
                    "n_buys": f.get("n_buys", 0),
                    "n_sells": f.get("n_sells", 0),
                    "dividend_entitled_twd": f.get("dividend_entitled", 0) / MONEY_SCALE,
                    "dividend_cash_twd": f.get("dividend_cash", 0) / MONEY_SCALE,
                    "realized_pnl_cum_twd": acct.realized / MONEY_SCALE,
                }
            )

    return RebuildResult(account_rows, position_rows, accounts, dates, held_mismatches, negative_cash)


def check_against_bank(bank: sqlite3.Connection, result: RebuildResult) -> dict:
    """Exact end-state checks against `accounts` and `positions`."""
    cash_bad, realized_bad, shares_bad, max_cost_diff = [], [], [], 0
    for agent, acct in result.accounts.items():
        row = bank.execute(
            "select cash_balance, realized_pnl from accounts where account_id = ?", (agent,)
        ).fetchone()
        if row["cash_balance"] != acct.cash:
            cash_bad.append((agent, acct.cash, row["cash_balance"]))
        if row["realized_pnl"] != acct.realized:
            realized_bad.append((agent, acct.realized, row["realized_pnl"]))
        booked = {
            (r["ticker"], r["market"]): (r["shares"], r["average_cost"])
            for r in bank.execute(
                "select ticker, market, shares, average_cost from positions where account_id = ? and shares > 0",
                (agent,),
            )
        }
        mine = {k: (p.shares, p.average_cost) for k, p in acct.positions.items()}
        for key in set(booked) | set(mine):
            b, m = booked.get(key, (0, 0)), mine.get(key, (0, 0))
            if b[0] != m[0]:
                shares_bad.append((agent, key[0], m[0], b[0]))
            else:
                max_cost_diff = max(max_cost_diff, abs(b[1] - m[1]))
    return {
        "agents": len(result.accounts),
        "cash_mismatches": cash_bad,
        "realized_mismatches": realized_bad,
        "share_mismatches": shares_bad,
        "max_average_cost_diff_twd": max_cost_diff / MONEY_SCALE,
        "held_mismatches": result.held_mismatches,
        "negative_cash": result.negative_cash,
    }


def parse_snapshot(text: str) -> dict:
    """Whole-TWD account figures printed in one daily snapshot."""
    out = {}
    for name, pattern in _SNAPSHOT_PATTERNS.items():
        m = pattern.search(text)
        out[name] = int(m.group(1).replace(",", "")) if m else None
    return out


def check_against_snapshots(state: sqlite3.Connection, result: RebuildResult, tolerance_twd: float = 1.0) -> dict:
    """Compare every rebuilt day with the snapshot the agent saw that day."""
    rebuilt = {(r["date"], r["agent_id"]): r for r in result.account_rows}
    compared, missing, bad = 0, 0, []
    worst = {"cash": 0.0, "holdings": 0.0, "total": 0.0}
    for row in state.execute("select agent_id, trade_date, snapshot_text from backtest_prompt_log"):
        mine = rebuilt.get((_to_date(row["trade_date"]), row["agent_id"]))
        if mine is None:
            missing += 1
            continue
        shown = parse_snapshot(row["snapshot_text"])
        if shown["cash"] is None or shown["total"] is None:
            missing += 1
            continue
        compared += 1
        diffs = {
            "cash": abs(mine["cash_twd"] - shown["cash"]),
            "holdings": abs(mine["holdings_value_twd"] - (shown["holdings"] or 0)),
            "total": abs(mine["account_value_twd"] - shown["total"]),
        }
        for k, v in diffs.items():
            worst[k] = max(worst[k], v)
        if max(diffs.values()) > tolerance_twd:
            bad.append((row["trade_date"], row["agent_id"], diffs))
    return {"compared": compared, "not_comparable": missing, "outside_tolerance": bad, "worst_diff_twd": worst}


_ACCOUNT_SCHEMA = pa.schema(
    [
        ("date", pa.date32()),
        ("agent_id", pa.string()),
        ("group", pa.string()),
        ("initial_capital_twd", pa.float64()),
        ("cash_twd", pa.float64()),
        ("receivable_twd", pa.float64()),
        ("holdings_value_twd", pa.float64()),
        ("account_value_twd", pa.float64()),
        ("n_positions", pa.int32()),
        ("buy_amount_twd", pa.float64()),
        ("sell_amount_twd", pa.float64()),
        ("commission_twd", pa.float64()),
        ("tax_twd", pa.float64()),
        ("net_trade_cash_twd", pa.float64()),
        ("n_buys", pa.int32()),
        ("n_sells", pa.int32()),
        ("dividend_entitled_twd", pa.float64()),
        ("dividend_cash_twd", pa.float64()),
        ("realized_pnl_cum_twd", pa.float64()),
    ]
)

_POSITION_SCHEMA = pa.schema(
    [
        ("date", pa.date32()),
        ("agent_id", pa.string()),
        ("ticker", pa.string()),
        ("market", pa.string()),
        ("shares", pa.int64()),
        ("average_cost_twd", pa.float64()),
        ("close_twd", pa.float64()),
        ("close_date", pa.date32()),
        ("market_value_twd", pa.float64()),
    ]
)


def write_tables(result: RebuildResult, out_dir: Path, name: str) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    accounts_path = out_dir / f"{name}_daily_accounts.parquet"
    positions_path = out_dir / f"{name}_daily_positions.parquet"
    pq.write_table(pa.Table.from_pylist(result.account_rows, schema=_ACCOUNT_SCHEMA), accounts_path, compression="zstd")
    pq.write_table(pa.Table.from_pylist(result.position_rows, schema=_POSITION_SCHEMA), positions_path, compression="zstd")
    return accounts_path, positions_path


def main(argv: list | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--run-dir", required=True, type=Path, help="run folder holding bank.sqlite")
    parser.add_argument("--out-dir", default=Path("data/run_records"), type=Path)
    parser.add_argument("--name", help="output file prefix; defaults to the run folder's name")
    parser.add_argument("--capital-table", type=Path,
                        help="starting capital CSV; used when the run has no backtest_state.sqlite")
    parser.add_argument("--no-snapshot-check", action="store_true", help="skip the daily snapshot comparison")
    args = parser.parse_args(argv)

    name = args.name or args.run_dir.name
    bank = _connect_readonly(args.run_dir / "bank.sqlite")
    state_path = args.run_dir / "backtest_state.sqlite"
    if state_path.exists():
        capital = load_initial_capital(_connect_readonly(state_path))
        capital_source = "backtest_state.sqlite"
    elif args.capital_table:
        capital = load_initial_capital_csv(args.capital_table)
        capital_source = str(args.capital_table)
    else:
        parser.error("the run has no backtest_state.sqlite: pass --capital-table")
    result = rebuild(bank, capital)
    report = check_against_bank(bank, result)

    print(f"{name}: {report['agents']} agents, {len(result.dates)} trading days "
          f"({_to_date(result.dates[0])} to {_to_date(result.dates[-1])})")
    print(f"  account rows: {len(result.account_rows):,} | position rows: {len(result.position_rows):,}")
    failed = False
    for label, key in [
        ("final cash vs accounts.cash_balance", "cash_mismatches"),
        ("final realized P&L vs accounts.realized_pnl", "realized_mismatches"),
        ("final shares vs positions.shares", "share_mismatches"),
        ("shares before each corporate action vs ledger", "held_mismatches"),
        ("days with negative cash", "negative_cash"),
    ]:
        n = len(report[key])
        failed |= n > 0
        print(f"  {label}: {'OK' if n == 0 else f'{n} MISMATCHES, first: {report[key][:3]}'}")
    print(f"  largest average-cost difference at the end: NT${report['max_average_cost_diff_twd']:.4f} per share")

    print(f"  starting capital from {capital_source}")
    if not args.no_snapshot_check and state_path.exists():
        snap = check_against_snapshots(_connect_readonly(state_path), result)
        n_bad = len(snap["outside_tolerance"])
        failed |= n_bad > 0
        print(f"  daily snapshots compared: {snap['compared']:,} (not comparable: {snap['not_comparable']:,}); "
              f"outside NT$1: {n_bad}; worst differences: "
              + ", ".join(f"{k} NT${v:.2f}" for k, v in snap["worst_diff_twd"].items()))
        if n_bad:
            print(f"    first: {snap['outside_tolerance'][:3]}")

    accounts_path, positions_path = write_tables(result, args.out_dir, name)
    print(f"  wrote {accounts_path} and {positions_path}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
