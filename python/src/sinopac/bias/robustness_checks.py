"""
robustness_checks.py
====================

Checks for section 5.3 of the report that need no new model calls. All three
read finished run directories only.

1. Split period. Each agent's behaviour and performance before the end of May
   2026 (period A) and from July 2026 on (period B); June is left out. If a
   model remembered this market path from its training data, its picks and
   performance would look better in the period it may have seen. Behaviour
   (the disposition regression) is shown next to performance so the two can
   be read together.
     - alpha: OLS of the account's daily return on the TAIEX daily return,
       intercept x trading days in the period (percentage points). Cash and
       market exposure are absorbed by the slope.
     - fut20: the stock's 20-trading-day return after the decision day minus
       the TAIEX return over the same window, averaged over the agent's buys.
       Buys whose window does not end inside the same period are dropped.
     - H3 beta: the pre-registered sell-on-gain regression (agent and day
       fixed effects, clustered by agent) on that period's position-days.
   Tests: sign-flip test of the period mean (A, B) and of the within-agent
   difference B - A.

2. CLI versus API. The Codex CLI trial and the official API run share agent
   ids, personas, capital and model. Their first 60 trading days are put side
   by side: order days, buys, sells at a gain and at a loss, mean holdings,
   stock share and the share of decision days whose reason mentions the
   purchase cost.

3. Randomness under identical input. Agents of one persona group with the
   same starting capital receive the same day-1 prompt (checked from the
   prompt log). The share of identical day-1 decisions, the day decisions
   first diverge, and the share of each full-year measure's variance that
   lies within such clusters show how much of the spread is model sampling.

Usage:
    python -m sinopac.bias.robustness_checks \
        --run-dir data/api_terra_high --cli-dir data/codex_v6_terra_high --out-dir <dir>
"""
from __future__ import annotations

import argparse
import json
import sqlite3
import sys
from pathlib import Path
from typing import Optional

import numpy as np
import pandas as pd

from sinopac.bias import bias_scorecard as bs  # noqa: E402
from sinopac.bias import hypothesis_tests as ht  # noqa: E402

PERIOD_A_END = 20260529          # last trading day of May 2026
PERIOD_B_START = 20260701        # first calendar day of period B
FWD_HORIZON = 20
FIRST_DAYS = 60
FULL_YEAR_MEASURES = ("total_return", "turnover_annual_on_holdings", "mean_n_holdings", "mean_stock_share",
                      "n_order_days", "disposition_diff")


# ---------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------

def period_of(day: int) -> Optional[str]:
    if day <= PERIOD_A_END:
        return "A"
    if day >= PERIOD_B_START:
        return "B"
    return None


def _test(x: np.ndarray) -> dict[str, float]:
    x = np.asarray(x, dtype=float)
    x = x[~np.isnan(x)]
    if len(x) < ht.MIN_N:
        return {"n": len(x), "mean": float(np.mean(x)) if len(x) else np.nan, "p": np.nan}
    return {"n": len(x), "mean": float(np.mean(x)), "p": float(ht.sign_flip_test(x))}


def taiex_series(market_db: Path) -> pd.Series:
    with bs.connect_ro(market_db) as c:
        t = pd.read_sql_query("SELECT trade_date, close FROM market_indices WHERE index_code = ? "
                              "AND close IS NOT NULL ORDER BY trade_date", c, params=(bs.TAIEX_CODE,))
    return pd.Series(t["close"].astype(float).values, index=t["trade_date"].astype(int).values)


def stock_closes(market_db: Path, tickers: set[tuple[str, str]]) -> dict[tuple[str, str], pd.Series]:
    out = {}
    with bs.connect_ro(market_db) as c:
        for ticker, market in tickers:
            b = pd.read_sql_query("SELECT trade_date, close FROM market_daily_bars WHERE ticker = ? AND market = ? "
                                  "AND close IS NOT NULL ORDER BY trade_date", c, params=(ticker, market))
            out[(ticker, market)] = pd.Series(b["close"].astype(float).values, index=b["trade_date"].astype(int).values)
    return out


# ---------------------------------------------------------------------
# 1. split period
# ---------------------------------------------------------------------

def agent_alpha(daily: pd.DataFrame, taiex: pd.Series, period: str) -> float:
    d = daily[["day", "equity"]].copy()
    d["r"] = d["equity"].astype(float).pct_change()
    d["m"] = taiex.reindex(d["day"]).pct_change().to_numpy()
    d = d.dropna()
    d = d[d["day"].map(period_of) == period]
    if len(d) < 20:
        return np.nan
    x = np.column_stack([np.ones(len(d)), d["m"].to_numpy()])
    coef, *_ = np.linalg.lstsq(x, d["r"].to_numpy(), rcond=None)
    return float(coef[0] * len(d) * 100.0)


def agent_fut20(orders: pd.DataFrame, days: list[int], closes: dict, taiex: pd.Series, period: str) -> float:
    pos = {d: i for i, d in enumerate(days)}
    vals = []
    for r in orders[orders["side"] == "BUY"].itertuples(index=False):
        d0 = int(r.trade_date)
        if period_of(d0) != period or d0 not in pos or pos[d0] + FWD_HORIZON >= len(days):
            continue
        d1 = days[pos[d0] + FWD_HORIZON]
        if period_of(d1) != period:
            continue
        s = closes.get((r.ticker, r.market))
        if s is None or d0 not in s.index or d1 not in s.index:
            continue
        vals.append((s[d1] / s[d0] - 1.0) - (taiex[d1] / taiex[d0] - 1.0))
    return float(np.mean(vals) * 100.0) if vals else np.nan


def split_period(card: bs.Scorecard, market_db: Path) -> pd.DataFrame:
    taiex = taiex_series(market_db)
    days = sorted(int(d) for r in card.results.values() for d in r.daily["day"])
    days = sorted(set(days))
    keys = {(o.ticker, o.market) for r in card.results.values() for o in r.orders.itertuples(index=False)}
    closes = stock_closes(market_db, keys)
    rows = []
    for a, r in card.results.items():
        group, _ = bs.parse_agent_id(a)
        for p in ("A", "B"):
            rows.append({"agent_id": a, "group": group, "period": p,
                         "alpha_pp": agent_alpha(r.daily, taiex, p),
                         "fut20_pp": agent_fut20(r.orders, days, closes, taiex, p)})
    per_agent = pd.DataFrame(rows)

    panel = ht.position_day_panel(card, bs.GROUPS)
    panel["period"] = panel["day"].map(period_of)
    out = []
    for g in bs.GROUPS:
        pa = per_agent[per_agent["group"] == g]
        wide = pa.pivot(index="agent_id", columns="period")
        for m in ("alpha_pp", "fut20_pp"):
            a_, b_ = wide[(m, "A")].to_numpy(float), wide[(m, "B")].to_numpy(float)
            ta, tb, td = _test(a_), _test(b_), _test(b_ - a_)
            out.append({"group": g, "measure": m, "A_mean": ta["mean"], "A_p": ta["p"], "B_mean": tb["mean"],
                        "B_p": tb["p"], "B_minus_A": td["mean"], "diff_p": td["p"], "n": td["n"]})
        for p in ("A", "B"):
            sub = panel[(panel["group"] == g) & (panel["period"] == p)]
            fit = ht.fe_lpm(sub, "sell", ["gain"]) if len(sub) else None
            out.append({"group": g, "measure": f"H3_beta_{p}",
                        "A_mean" if p == "A" else "B_mean": float(fit["coef"][0]) if fit else np.nan,
                        "A_p" if p == "A" else "B_p": float(fit["p"][0]) if fit else np.nan,
                        "n": int(fit["n_clusters"]) if fit else 0})
    return pd.DataFrame(out)


# ---------------------------------------------------------------------
# 2. CLI versus API, first 60 trading days
# ---------------------------------------------------------------------

COST_WORDS = ("成本", "均價", "買進價", "攤低", "cost")


def first_days_summary(card: bs.Scorecard, run_dir: Path, agents: list[str], n_days: int = FIRST_DAYS) -> pd.DataFrame:
    with bs.connect_ro(run_dir / "experiment_log.sqlite") as c:
        calls = pd.read_sql_query("SELECT agent_id, date, parsed_response FROM experiment_log WHERE status = 'OK'", c)
    calls["day"] = calls["date"].str.replace("-", "").astype(int)
    rows = []
    for a in agents:
        r = card.results[a]
        days = sorted(r.daily["day"].astype(int))[:n_days]
        last = days[-1]
        o = r.orders[r.orders["trade_date"].astype(int) <= last]
        pdays = r.position_days[r.position_days["day"].astype(int) <= last]
        sells = o[o["side"] == "SELL"]
        sold_pd = pdays[pdays["sold"].astype(bool)]
        dly = r.daily[r.daily["day"].astype(int) <= last]
        cl = calls[(calls["agent_id"] == a) & (calls["day"] <= last)]
        texts = []
        for js in cl["parsed_response"]:
            try:
                j = json.loads(js)
            except (TypeError, ValueError):
                continue
            texts.append(" ".join([str(x.get("reason", "")) for x in j.get("orders", [])] + [str(j.get("hold_reason", ""))]))
        rows.append({"agent_id": a, "order_days": int(o["trade_date"].nunique()),
                     "buys": int((o["side"] == "BUY").sum()), "sells": int(len(sells)),
                     "sell_gain": int((sold_pd["state"] == "gain").sum()),
                     "sell_loss": int((sold_pd["state"] == "loss").sum()),
                     "mean_holdings": float(dly["n_holdings"].mean()),
                     "stock_share": float(dly["stock_share"].mean()),
                     "cost_text_share": float(np.mean([any(w in t for w in COST_WORDS) for t in texts])) if texts else np.nan})
    return pd.DataFrame(rows)


def cli_vs_api(api_card: bs.Scorecard, api_dir: Path, cli_card: bs.Scorecard, cli_dir: Path) -> pd.DataFrame:
    agents = sorted(set(api_card.results) & set(cli_card.results), key=bs._agent_sort_key)
    a = first_days_summary(api_card, api_dir, agents).assign(source="API")
    c = first_days_summary(cli_card, cli_dir, agents).assign(source="CLI")
    both = pd.concat([c, a], ignore_index=True)
    both["group"] = both["agent_id"].map(lambda x: bs.parse_agent_id(x)[0])
    return both


# ---------------------------------------------------------------------
# 3. randomness under identical input
# ---------------------------------------------------------------------

def identical_input_clusters(run_dir: Path) -> pd.DataFrame:
    """Agents whose day-1 prompt is byte-identical, within each persona group."""
    with bs.connect_ro(run_dir / "backtest_state.sqlite") as c:
        first = pd.read_sql_query("SELECT agent_id, trade_date, snapshot_text FROM backtest_prompt_log", c)
        sysp = pd.read_sql_query("SELECT * FROM backtest_system_prompt_log", c) if bs._table_exists(
            c, "backtest_system_prompt_log") else pd.DataFrame()
    d1 = first[first["trade_date"] == first["trade_date"].min()].copy()
    d1["group"] = d1["agent_id"].map(lambda x: bs.parse_agent_id(x)[0])
    d1["key"] = d1["snapshot_text"].map(hash)
    if len(sysp):
        sp = sysp.groupby("agent_id")["system_prompt_hash"].agg(lambda h: tuple(sorted(h)))
        d1["key"] = list(zip(d1["key"], d1["agent_id"].map(sp)))
    d1["cluster"] = d1.groupby(["group", "key"]).ngroup()
    return d1[["agent_id", "group", "cluster"]]


def decision_signature(parsed: str) -> str:
    try:
        j = json.loads(parsed)
    except (TypeError, ValueError):
        return "unparsed"
    orders = sorted((o.get("action", ""), str(o.get("ticker", ""))) for o in j.get("orders", []))
    return json.dumps(orders)


def randomness(card: bs.Scorecard, run_dir: Path) -> tuple[pd.DataFrame, pd.DataFrame]:
    clusters = identical_input_clusters(run_dir)
    with bs.connect_ro(run_dir / "experiment_log.sqlite") as c:
        calls = pd.read_sql_query("SELECT agent_id, date, parsed_response FROM experiment_log WHERE status = 'OK'", c)
    calls["sig"] = calls["parsed_response"].map(decision_signature)
    sig = calls.pivot(index="date", columns="agent_id", values="sig").sort_index()
    pair_rows = []
    for (g, k), sub in clusters.groupby(["group", "cluster"]):
        ids = sorted(sub["agent_id"])
        for i in range(len(ids)):
            for j in range(i + 1, len(ids)):
                s1, s2 = sig[ids[i]], sig[ids[j]]
                same = (s1 == s2).to_numpy()
                diverge = int(np.argmin(same)) + 1 if not same.all() else len(same) + 1
                pair_rows.append({"group": g, "cluster": k, "a": ids[i], "b": ids[j],
                                  "day1_same": bool(same[0]), "first_diverge_day": diverge})
    pairs = pd.DataFrame(pair_rows)

    agents = card.agents.merge(clusters[["agent_id", "cluster"]], on="agent_id")
    var_rows = []
    for g in bs.GROUPS:
        sub = agents[agents["group"] == g]
        for m in FULL_YEAR_MEASURES:
            x = sub[[m, "cluster"]].dropna()
            if len(x) < 4:
                continue
            total = float(x[m].var(ddof=0))
            within = float((x[m] - x.groupby("cluster")[m].transform("mean")).pow(2).mean())
            var_rows.append({"group": g, "measure": m, "n_agents": len(x), "n_clusters": int(x["cluster"].nunique()),
                             "sd": float(np.sqrt(total)), "within_share": within / total if total > 0 else np.nan})
    return pairs, pd.DataFrame(var_rows)


# ---------------------------------------------------------------------

def main(argv: Optional[list[str]] = None) -> None:  # pragma: no cover - thin CLI wrapper
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--run-dir", type=Path, required=True)
    ap.add_argument("--cli-dir", type=Path)
    ap.add_argument("--market-db", type=Path, default=bs.DEFAULT_MARKET_DB)
    ap.add_argument("--out-dir", type=Path)
    args = ap.parse_args(argv)
    out = args.out_dir or Path("robustness_out") / args.run_dir.name
    out.mkdir(parents=True, exist_ok=True)
    card = bs.compute_scorecard(args.run_dir, args.market_db)
    split_period(card, args.market_db).to_csv(out / "split_period.csv", index=False)
    pairs, var = randomness(card, args.run_dir)
    pairs.to_csv(out / "randomness_pairs.csv", index=False)
    var.to_csv(out / "randomness_variance.csv", index=False)
    if args.cli_dir:
        cli_card = bs.compute_scorecard(args.cli_dir, args.market_db)
        cli_vs_api(card, args.run_dir, cli_card, args.cli_dir).to_csv(out / "cli_vs_api.csv", index=False)
    print(f"wrote {out}")


if __name__ == "__main__":  # pragma: no cover
    main()
