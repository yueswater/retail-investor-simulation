"""Publish the supported CLI measures, using audited point-in-time daily books.

The underlying scorecard is shared by all personas. Legacy retrospective
dividend sensitivities and whole-period timing benchmarks are not published.
No simulation or model call is made here; SQLite inputs are opened read-only.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
import pandas as pd

try:
    from . import bias_scorecard as core
except ImportError:  # direct script entry point
    from sinopac.bias import bias_scorecard as core


MEASURES = """initial_capital_twd n_backtest_days mean_stock_share days_fully_cash
n_days_with_holdings n_distinct_stocks_held mean_n_holdings mean_hhi top_stock_buy_share
total_buy_value_twd traded_value_to_capital turnover_annual_oneway turnover_annual_on_holdings
fees_twd fees_to_capital n_order_days n_buy_orders n_sell_orders n_buys n_sells n_orders_not_filled
final_equity_twd total_return gain_days gain_sell_days loss_days loss_sell_days flat_days
p_sell_gain p_sell_loss disposition_diff odean_rg odean_pg odean_rl odean_pl pgr plr pgr_minus_plr
adds_at_gain adds_at_loss add_rate_gain add_rate_loss
attention_abs1d_pct_mean n_attention_abs1d attention_volrel_pct_mean n_attention_volrel
n_buys_r1 buys_after_up_n buys_after_up_share n_sells_r1 sells_after_down_n sells_after_down_share
prior1_buy_mean prior1_sell_mean prior5_buy_mean prior5_sell_mean prior20_buy_mean prior20_sell_mean
n_orders_lot_eligible lot50_n lot50_share lot100_n lot100_share lot1000_n lot1000_share text_n_days""".split()
MEASURES += [f"text_{theme}_{suffix}" for theme in core.THEME_KEYWORDS for suffix in ("days", "share")]
HEADLINE = """p_sell_gain p_sell_loss disposition_diff pgr_minus_plr add_rate_gain add_rate_loss
add_loss_minus_gain n_buys n_sells n_order_days mean_stock_share mean_n_holdings mean_hhi
turnover_annual_oneway turnover_annual_on_holdings fees_to_capital total_return
attention_abs1d_pct_mean attention_volrel_pct_mean buys_after_up_share sells_after_down_share""".split()


def curated_agents(card, daily: pd.DataFrame):
    """Reconcile published daily books, then replace equity-based measures.

    Daily cash, stock value and position count must agree with the common
    replay. Receivable differences are permitted only because the published
    replay uses the amounts available on each date. Final equity must agree.
    """
    a = card.agents[["agent_id", "group", "agent_number", *MEASURES]].copy()
    if daily.duplicated(["agent_id", "date"]).any():
        raise ValueError("duplicate daily account keys")
    if set(daily.agent_id) != set(a.agent_id):
        raise ValueError("daily accounts and scorecard agent IDs differ")
    revisions = []
    for idx, r in a.iterrows():
        d = daily[daily.agent_id == r.agent_id].sort_values("date").copy()
        d["day"] = pd.to_datetime(d.date).dt.strftime("%Y%m%d").astype(int)
        old = card.results[r.agent_id].daily.sort_values("day")
        if d.day.tolist() != old.day.tolist():
            raise ValueError(f"{r.agent_id}: different analysis dates")
        for new_col, old_col, scale in [("cash_twd", "cash", core.MONEY_SCALE),
                                        ("holdings_value_twd", "stock_value", core.MONEY_SCALE),
                                        ("n_positions", "n_holdings", 1)]:
            if not np.allclose(d[new_col], old[old_col].to_numpy() / scale, rtol=0, atol=0.00011):
                raise ValueError(f"{r.agent_id}: replay mismatch in {new_col}")
        if not np.allclose(d.initial_capital_twd, r.initial_capital_twd, rtol=0, atol=0.00011):
            raise ValueError(f"{r.agent_id}: starting capital mismatch")
        if not np.allclose(d.account_value_twd, d.cash_twd + d.receivable_twd + d.holdings_value_twd,
                           rtol=0, atol=0.00011):
            raise ValueError(f"{r.agent_id}: equity identity mismatch")
        if not np.isclose(d.account_value_twd.iloc[-1], r.final_equity_twd, rtol=0, atol=0.00011):
            raise ValueError(f"{r.agent_id}: final equity mismatch")
        diff = d.receivable_twd.to_numpy() - old.receivable.to_numpy() / core.MONEY_SCALE
        revisions.append(dict(agent_id=r.agent_id, changed_days=int((abs(diff) > 0.00011).sum()),
                              max_abs_receivable_difference_twd=float(abs(diff).max())))
        gross = float((d.buy_amount_twd + d.sell_amount_twd).sum())
        span = (pd.Timestamp(d.date.iloc[-1]) - pd.Timestamp(d.date.iloc[0])).days
        a.loc[idx, "mean_stock_share"] = (d.holdings_value_twd / d.account_value_twd).mean()
        a.loc[idx, "turnover_annual_oneway"] = gross / 2 / d.account_value_twd.mean() * 365.25 / span
        a.loc[idx, "total_return"] = d.account_value_twd.iloc[-1] / r.initial_capital_twd - 1
    a["add_loss_minus_gain"] = a.add_rate_loss - a.add_rate_gain
    return a, revisions


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def publish_model(source_root: Path, repo: Path, out: Path, model: str):
    raw = source_root / "data" / f"codex_{model}_attention_v1"
    card = core.compute_scorecard(raw / "run", raw / "inputs/market.sqlite", raw / "inputs/agent_capital.csv")
    daily_path = repo / "data/run_records" / f"cli_{model}_high_daily_accounts.parquet"
    agents, corrections = curated_agents(card, pd.read_parquet(daily_path))
    if agents.groupby("group").size().to_dict() != {g: 20 for g in core.GROUPS}:
        raise ValueError(f"{model}: expected 20 agents per persona")
    if not card.agents.dq_n_decision_days.eq(241).all() or not card.agents.dq_reconciled_with_bank.all():
        raise ValueError(f"{model}: incomplete or unreconciled run")
    directions = {a: r.daily.set_index("day").net_direction for a, r in card.results.items()}
    groups = core.group_statistics(agents, directions)
    groups.loc[groups.kind.eq("herding"), "kind"] = "trade_synchrony"
    groups["inference_scope"] = "exploratory; unadjusted p-values; paired by initial capital/agent number"
    dest = out / f"cli_{model}_high"
    dest.mkdir(parents=True, exist_ok=True)
    agents.to_csv(dest / "agent_metrics.csv", index=False)
    groups.to_csv(dest / "group_comparisons.csv", index=False)
    dq = card.agents[["agent_id", "group", *[c for c in card.agents if c.startswith("dq_")]]]
    dq.to_csv(dest / "quality_by_agent.csv", index=False)
    missing = []
    for group, frame in agents.groupby("group"):
        for col in agents.select_dtypes(include="number").columns:
            missing.append(dict(group=group, metric=col, n_total=len(frame), n_valid=int(frame[col].notna().sum()),
                                n_missing=int(frame[col].isna().sum())))
    pd.DataFrame(missing).to_csv(dest / "missingness.csv", index=False)
    quality = dict(card.run_quality)
    quality["run_dir"] = f"data/codex_{model}_attention_v1/run"
    quality["market_db"] = f"data/codex_{model}_attention_v1/inputs/market.sqlite"
    quality["equity_source"] = str(daily_path.relative_to(repo))
    quality["point_in_time_receivable_corrections"] = corrections
    quality["source_sha256"] = {str(p.relative_to(source_root)): sha256(p) for p in [
        raw / "run/bank.sqlite", raw / "run/backtest_state.sqlite", raw / "run/experiment_log.sqlite",
        raw / "inputs/market.sqlite", raw / "inputs/agent_capital.csv"]}
    quality["source_sha256"][str(daily_path.relative_to(repo))] = sha256(daily_path)
    quality["not_published"] = ["retrospective dividend-adjusted disposition", "whole-period timing benchmarks",
                                "Kumar lottery preference", "emotion causality", "social imitation causality"]
    (dest / "quality.json").write_text(json.dumps(quality, ensure_ascii=False, indent=2) + "\n")
    result = groups[(groups.kind.eq("group_mean") & groups.metric.isin(HEADLINE)) |
                    groups.kind.eq("trade_synchrony")].copy()
    result.insert(0, "model", model)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path, required=True, help="checkout containing completed raw runs")
    parser.add_argument("--out-dir", type=Path, default=core.PROJECT_ROOT / "results")
    args = parser.parse_args()
    tables = [publish_model(args.source_root.resolve(), core.PROJECT_ROOT, args.out_dir, m) for m in ("sol", "terra")]
    pd.concat(tables, ignore_index=True).to_csv(args.out_dir / "summary.csv", index=False)
    paths = sorted(p for p in args.out_dir.rglob("*") if p.is_file() and p.name != "SHA256SUMS")
    (args.out_dir / "SHA256SUMS").write_text("".join(f"{sha256(p)}  {p.relative_to(args.out_dir)}\n" for p in paths))
    print(f"Published 120 agents and 6 persona/model groups to {args.out_dir}")


if __name__ == "__main__":
    main()
