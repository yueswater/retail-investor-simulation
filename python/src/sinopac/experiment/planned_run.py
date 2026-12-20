"""
planned_run.py
==============

Print the settings of one planned run from config/experiments.yaml
(`planned_runs.<name>`) as NAME=value lines that mac.sh exports.

    python -m sinopac.experiment.planned_run terra_high
    RUN_NAME=terra_high
    OPENAI_MODEL=gpt-6.1-terra
    OPENAI_REASONING_EFFORT=high
    MAX_TOTAL_COST_USD=2.5
    FLEET_MAX_COST_USD=95
    PLANNED_TRIPLES=20
    PLANNED_PAIRS_TO=20
    PLANNED_AGENT_LIST=neutral-01:neutral,demographic-01:demographic,retail-01:retail,...

A run covers two kinds of agent numbers:

* triples: numbers 1..triples run in all three groups (neutral,
  demographic, retail);
* pairs: numbers triples+1..pairs_to run in neutral and demographic only.
  `pairs_to` equal to `triples`, or absent, means there are no pairs.

PLANNED_AGENT_LIST is the explicit list for `fleet_runner --agents`, in
launch order: every triple first (neutral, demographic, retail of number
1, then of number 2, ...), then every pair (neutral, demographic).

The official runs spend real money, so the command a person types should
be short and the numbers should come from one reviewed file. Every value
is checked here; on any problem the script prints nothing on stdout and
exits 1, so mac.sh cannot start a paid run with half a configuration.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import math
import re
import sys
from pathlib import Path
from typing import Optional

import yaml

PROJECT_ROOT = REPO_ROOT
DEFAULT_EXPERIMENTS_PATH = PROJECT_ROOT / "config" / "experiments.yaml"
PROFILES = ("neutral", "demographic", "retail")
PAIR_PROFILES = ("neutral", "demographic")       # the groups that run beyond the triples
EFFORTS = ("low", "medium", "high", "xhigh")
SAFE = re.compile(r"^[A-Za-z0-9._-]+$")        # values go through a shell `export`


class PlannedRunError(ValueError):
    """The planned run is missing or one of its settings is not usable."""


def _positive_number(run: dict, key: str, name: str) -> float:
    value = run.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value <= 0:
        raise PlannedRunError(f"planned_runs.{name}.{key} must be a number greater than 0, got {value!r}")
    return float(value)


def _whole_number(run: dict, key: str, name: str) -> int:
    value = run.get(key)
    if isinstance(value, bool) or not isinstance(value, int) or value < 1:
        raise PlannedRunError(f"planned_runs.{name}.{key} must be a whole number of at least 1, got {value!r}")
    return value


def agent_list(triples: int, pairs_to: int) -> list[tuple[str, str]]:
    """(agent id, profile) of every agent of a run, in launch order.

    Ids follow agent_id_format in config/experiments.yaml ("{profile}-{index:02d}"),
    the same ids fleet_runner and the bank accounts use."""
    agents = [(f"{p}-{n:02d}", p) for n in range(1, triples + 1) for p in PROFILES]
    agents += [(f"{p}-{n:02d}", p) for n in range(triples + 1, pairs_to + 1) for p in PAIR_PROFILES]
    return agents


def settings(name: str, experiments_path: Path = DEFAULT_EXPERIMENTS_PATH) -> dict[str, str]:
    """Validated settings of planned run `name`, in the order mac.sh exports them."""
    if not SAFE.match(name) or not re.match(r"^[A-Za-z0-9_-]+$", name):
        raise PlannedRunError(f"run name {name!r} may only use letters, digits, '_' and '-'")
    config = yaml.safe_load(Path(experiments_path).read_text(encoding="utf-8")) or {}
    runs = config.get("planned_runs") or {}
    run = runs.get(name)
    if not isinstance(run, dict):
        known = ", ".join(sorted(runs)) or "none"
        raise PlannedRunError(f"no planned run named {name!r} in {experiments_path} (known: {known})")

    model = run.get("model")
    if not isinstance(model, str) or not SAFE.match(model):
        raise PlannedRunError(f"planned_runs.{name}.model is missing or has unusual characters: {model!r}")
    effort = run.get("reasoning_effort")
    if effort not in EFFORTS:
        raise PlannedRunError(f"planned_runs.{name}.reasoning_effort must be one of {', '.join(EFFORTS)}, got {effort!r}")

    if "agents_per_profile" in run:
        raise PlannedRunError(
            f"planned_runs.{name}.agents_per_profile is no longer used; give triples and pairs_to instead")
    triples = _whole_number(run, "triples", name)
    pairs_to = _whole_number(run, "pairs_to", name) if run.get("pairs_to") is not None else triples
    if pairs_to < triples:
        raise PlannedRunError(
            f"planned_runs.{name}.pairs_to ({pairs_to}) is smaller than triples ({triples})")
    profiles = config.get("profiles") or {}
    for profile in PROFILES:
        # pairs_to >= triples here, so it is the highest number the run uses
        covered = (profiles.get(profile) or {}).get("agents")
        if isinstance(covered, bool) or not isinstance(covered, int) or pairs_to > covered:
            raise PlannedRunError(
                f"planned_runs.{name} uses agent numbers up to {pairs_to}, but profiles.{profile}.agents is {covered!r}: "
                "the persona and capital tables do not cover that many agents")
    agents = agent_list(triples, pairs_to)

    per_agent = _positive_number(run, "max_cost_per_agent_usd", name)
    fleet = _positive_number(run, "max_fleet_cost_usd", name)
    if per_agent > fleet:
        raise PlannedRunError(
            f"planned_runs.{name}: max_cost_per_agent_usd ({per_agent:g}) is larger than max_fleet_cost_usd ({fleet:g})")

    return {
        "RUN_NAME": name,
        "OPENAI_MODEL": model,
        "OPENAI_REASONING_EFFORT": effort,
        "MAX_TOTAL_COST_USD": f"{per_agent:g}",
        "FLEET_MAX_COST_USD": f"{fleet:g}",
        "PLANNED_TRIPLES": str(triples),
        "PLANNED_PAIRS_TO": str(pairs_to),
        "PLANNED_AGENT_LIST": ",".join(f"{agent}:{profile}" for agent, profile in agents),
    }


def main(argv: Optional[list[str]] = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    if len(args) != 1:
        print("usage: planned_run.py <name in planned_runs>", file=sys.stderr)
        return 2
    try:
        found = settings(args[0], DEFAULT_EXPERIMENTS_PATH)
    except PlannedRunError as exc:
        print(str(exc), file=sys.stderr)
        return 1
    for key, value in found.items():
        print(f"{key}={value}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
