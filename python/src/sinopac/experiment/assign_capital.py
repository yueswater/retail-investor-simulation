"""
assign_capital.py
=================

Builds the per-agent starting-capital table (config/agent_capital.csv by
default) from config/capital.yaml and the pre-sampled demographic
backgrounds in config/agent_personas.csv. The table is read unchanged by
bank_server and backtest_runner when CAPITAL_TABLE_PATH is set; this
script is the only thing that ever writes it.

Run from the repository root:

    python -m sinopac.experiment.assign_capital            # build or extend
    python -m sinopac.experiment.assign_capital --check    # verify, write nothing

What the script guarantees
--------------------------
1. Nothing is estimated. The capital for a household_income label is the
   official mean disposable income of that bracket
   (``mean_disposable_income_by_household_income``) times ``multiplier``,
   rounded half up to a whole NT$. The multiplier is read from the YAML
   text exactly (a decimal such as 0.5 never passes through a binary
   float) and the product is computed in exact rational arithmetic.
   ``derive_capital`` is the only place an amount is computed. The
   official figures must be whole numbers as published; the source must
   name agency, table, period, published date and URL, and the published
   date must be strictly earlier than ``backtest_start`` in
   config/market.yaml. While ``status`` is ``pending`` the script refuses.
   All problems are collected and printed together; the exit status is 2
   and no file is touched.

2. Bounds are checked, never applied. Every computed capital is at least 1.
   ``floor_twd`` is optional; when given, a computed capital below it is
   reported as an error, never raised to the floor. capital x 10000 must
   fit in a signed 64-bit integer because the C side stores money scaled
   by 10000.

3. The design is paired. profiles.neutral, profiles.demographic and
   profiles.retail in config/experiments.yaml must have the same number of
   agents N. For n = 1..N the rows neutral-n, demographic-n, retail-n
   (ids from ``agent_id_format``) all carry the capital derived from the
   ``household_income`` label that demographic-n drew in the persona
   table. Nothing else influences an amount.

4. The inputs agree with each other. The persona table has exactly the
   demographic agents 1..N, each with a household_income label that has an
   official figure; the keys of the figures and the household_income
   labels in config/persona_distributions.yaml match in both directions,
   so a typo cannot sit unused and a newly sampled agent cannot hit an
   unmapped bracket.

5. The committed table is protected, with the same contract as
   sample_personas.py. Identical output reports "unchanged". Output that
   only appends rows (for example after raising N) is written. Output
   that would change or drop an existing row (for example after changing
   the multiplier) is refused unless --force is given, and the refusal
   names the affected agent ids.

6. Output is byte-for-byte reproducible: CSV ``agent_id,initial_capital_twd``
   written with the csv module (QUOTE_MINIMAL, "\\n" line endings, UTF-8
   without BOM, amounts as plain digits) plus a sidecar
   ``<table>.meta.json`` recording the SHA-256 of the capital config and
   of the persona table, the multiplier, the floor, rule_note, the source
   block, the official figures, the derived capital per label, N, and the
   label that determined each pair's amount. No timestamps.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import io
import json
import math
import sys
from dataclasses import dataclass
from datetime import date
from decimal import Decimal, InvalidOperation
from fractions import Fraction
from pathlib import Path
from typing import Any, Optional, Sequence

import yaml


from sinopac.experiment import sample_personas as sp  # noqa: E402
from sinopac.experiment.sample_personas import (  # noqa: E402
    SOURCE_FIELDS,
    ValidationFailed,
    _bad_label_chars,
    _is_int,
    _jsonable,
    _list_ids,
    _load_yaml,
    _nonempty_str,
    _parse_date,
    _read_or_none,
    _resolve,
    _write_atomic,
    compare_tables,
    sidecar_path,
)

PROJECT_ROOT = sp.PROJECT_ROOT
DEFAULT_CAPITAL_PATH = PROJECT_ROOT / "config" / "capital.yaml"
DEFAULT_EXPERIMENTS_PATH = sp.DEFAULT_EXPERIMENTS_PATH
DEFAULT_DISTRIBUTIONS_PATH = sp.DEFAULT_DISTRIBUTIONS_PATH
DEFAULT_MARKET_PATH = sp.DEFAULT_MARKET_PATH

STATUSES = ("pending", "ready")
PROFILES = ("neutral", "demographic", "retail")  # row order within each pair
PERSONA_PROFILE = "demographic"
ID_COLUMN = sp.ID_COLUMN
INCOME_COLUMN = "household_income"
AMOUNT_COLUMN = "initial_capital_twd"
HEADER = (ID_COLUMN, AMOUNT_COLUMN)
FIGURES_KEY = "mean_disposable_income_by_household_income"

# The C side stores money as int64 scaled by 10000.
MONEY_SCALE = 10000
INT64_MAX = 2**63 - 1
MAX_AMOUNT_TWD = INT64_MAX // MONEY_SCALE


# --------------------------------------------------------------------------
# Data model
# --------------------------------------------------------------------------


@dataclass(frozen=True)
class Pair:
    index: int
    agent_ids: tuple[str, ...]  # one per profile, in PROFILES order
    household_income: str
    amount_twd: int


@dataclass(frozen=True)
class Plan:
    """Everything needed to render the table and its sidecar."""

    multiplier: Decimal
    floor_twd: Optional[int]
    rule_note: str
    source: dict[str, Any]
    figures: tuple[tuple[str, int], ...]   # official, config order
    capital: tuple[tuple[str, int], ...]   # derived, same order
    agent_id_format: str
    pairs: tuple[Pair, ...]
    capital_sha256: str
    personas_sha256: str
    table_path: Path


# --------------------------------------------------------------------------
# Exact YAML numbers and the capital rule
# --------------------------------------------------------------------------


class _ExactLoader(yaml.SafeLoader):
    """SafeLoader that turns YAML floats into Decimal built from the
    scalar's own text, so 0.5 or 2.5 never becomes a binary float."""


def _construct_exact_float(loader: yaml.SafeLoader, node: yaml.Node) -> Decimal:
    text = str(loader.construct_scalar(node)).replace("_", "").strip()
    lowered = text.lower()
    if lowered.endswith(".inf"):
        return Decimal("-Infinity") if lowered.startswith("-") else Decimal("Infinity")
    if lowered == ".nan":
        return Decimal("NaN")
    try:
        return Decimal(text)
    except InvalidOperation:  # e.g. YAML 1.1 sexagesimal; keep the parser's value
        return Decimal(repr(yaml.SafeLoader.construct_yaml_float(loader, node)))


_ExactLoader.add_constructor("tag:yaml.org,2002:float", _construct_exact_float)


def load_capital_yaml(path: Path, problems: list[str]) -> Optional[dict]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = yaml.load(f, Loader=_ExactLoader)  # noqa: S506 (SafeLoader subclass)
    except OSError as exc:
        problems.append(f"cannot read {path}: {exc.strerror or exc}")
        return None
    except yaml.YAMLError as exc:
        problems.append(f"cannot parse {path}: {exc}")
        return None
    if not isinstance(data, dict):
        problems.append(f"{path}: top level must be a mapping")
        return None
    return data


def derive_capital(figure: int, multiplier: Decimal) -> int:
    """Official figure x multiplier, rounded half up to a whole NT$.
    The single place where an amount is computed. Exact arithmetic."""
    x = Fraction(figure) * Fraction(multiplier)
    return math.floor(x + Fraction(1, 2))


def _describe(value: Any) -> str:
    if isinstance(value, Decimal):
        return f"{value} (a decimal number)"
    if isinstance(value, float):
        return f"{value!r} (a decimal number)"
    return f"{value!r} ({type(value).__name__})"


# --------------------------------------------------------------------------
# Validation
# --------------------------------------------------------------------------


def check_multiplier(value: Any) -> tuple[Optional[Decimal], list[str]]:
    if value is None or value == "":
        return None, ["multiplier is empty; must be a positive number"]
    if isinstance(value, bool) or not isinstance(value, (int, Decimal)):
        return None, [f"multiplier is {_describe(value)}; must be a positive number written as plain digits"]
    m = Decimal(value)
    if not m.is_finite():
        return None, [f"multiplier is {value}; must be a finite positive number"]
    if m <= 0:
        return None, [f"multiplier is {value}; must be greater than 0"]
    return m, []


def check_floor(value: Any) -> tuple[Optional[int], list[str]]:
    """floor_twd is optional; empty means no floor."""
    if value is None or value == "":
        return None, []
    if not _is_int(value) or value <= 0:
        return None, [f"floor_twd is {_describe(value)}; leave it empty or give a positive whole number of NT$"]
    if value > MAX_AMOUNT_TWD:
        return None, [f"floor_twd is {value}; must be at most {MAX_AMOUNT_TWD}"]
    return value, []


def check_source(source: Any, cutoff: Optional[date]) -> list[str]:
    """Same rules as a ready variable's source block in sample_personas.py."""
    if not isinstance(source, dict):
        return [f"source must be a mapping with {', '.join(SOURCE_FIELDS)}"]
    problems: list[str] = []
    for field in SOURCE_FIELDS:
        if field != "published_date" and not _nonempty_str(source.get(field)):
            problems.append(f"source.{field} is empty (must be a non-empty string)")
    raw_date = source.get("published_date")
    published = _parse_date(raw_date)
    if raw_date in (None, ""):
        problems.append("source.published_date is empty")
    elif published is None:
        problems.append(f"source.published_date {raw_date!r} is not a valid YYYY-MM-DD date")
    elif cutoff is not None and not published < cutoff:
        problems.append(
            f"source.published_date {published.isoformat()} is not before backtest_start "
            f"{cutoff.isoformat()}; use a release that was public before the simulation begins"
        )
    return problems


def check_capital(where: str, capital: int, floor: Optional[int]) -> list[str]:
    problems: list[str] = []
    if capital < 1:
        problems.append(f"{where}: computed capital is {capital}; must be at least 1")
    elif floor is not None and capital < floor:
        problems.append(
            f"{where}: computed capital {capital} is below floor_twd {floor}; "
            "change the rule or the floor (not raised automatically)"
        )
    if capital > MAX_AMOUNT_TWD:
        problems.append(
            f"{where}: computed capital {capital}; capital x {MONEY_SCALE} must fit in a signed "
            f"64-bit integer (at most {MAX_AMOUNT_TWD})"
        )
    return problems


@dataclass(frozen=True)
class CapitalRule:
    multiplier: Optional[Decimal]
    floor: Optional[int]
    rule_note: str
    figures: dict[str, int]   # valid official figures
    capital: dict[str, int]   # derived from them
    keys: tuple[str, ...]     # every string key, valid figure or not


def check_capital_config(cap: dict, cutoff: Optional[date]) -> tuple[CapitalRule, list[str]]:
    """Validate status, multiplier, floor, rule_note, source and the
    official figures, and derive the capital per label."""
    problems: list[str] = []

    status = cap.get("status")
    if status == "pending":
        problems.append("status is pending: the capital rule is not final (set status: ready when it is)")
    elif status not in STATUSES:
        problems.append(f"status is {status!r}; must be one of {', '.join(STATUSES)}")

    multiplier, m_problems = check_multiplier(cap.get("multiplier"))
    problems.extend(m_problems)
    floor, f_problems = check_floor(cap.get("floor_twd"))
    problems.extend(f_problems)

    rule_note = cap.get("rule_note")
    if not _nonempty_str(rule_note):
        problems.append("rule_note is empty; write the income-to-capital rule and its source")
        rule_note = rule_note if isinstance(rule_note, str) else ""

    problems.extend(check_source(cap.get("source"), cutoff))

    raw = cap.get(FIGURES_KEY)
    figures: dict[str, int] = {}
    capital: dict[str, int] = {}
    keys: list[str] = []
    if not isinstance(raw, dict) or not raw:
        problems.append(f"{FIGURES_KEY} must be a non-empty mapping from household_income label to NT$")
        raw = {}
    for label, value in raw.items():
        where = f"{FIGURES_KEY}[{label!r}]"
        if not _nonempty_str(label):
            problems.append(f"{where}: key must be a non-empty string label")
            continue
        keys.append(label)
        if value is None or value == "":
            problems.append(f"{where} is empty; fill in the official figure in whole NT$")
            continue
        if not _is_int(value) or value <= 0:
            problems.append(f"{where} is {_describe(value)}; must be a positive whole number of NT$ as published")
            continue
        figures[label] = value
        if multiplier is not None:
            amount = derive_capital(value, multiplier)
            amount_problems = check_capital(where, amount, floor)
            problems.extend(amount_problems)
            if not amount_problems:
                capital[label] = amount
    rule = CapitalRule(multiplier, floor, rule_note, figures, capital, tuple(keys))
    return rule, problems


def income_labels(dist: dict) -> tuple[list[str], list[str]]:
    """household_income labels in config order from the distributions file."""
    variables = dist.get("variables")
    block = variables.get(INCOME_COLUMN) if isinstance(variables, dict) else None
    if not isinstance(block, dict):
        return [], [f"persona distributions: variables.{INCOME_COLUMN} is missing"]
    if block.get("status") == "excluded":
        return [], [f"persona distributions: variables.{INCOME_COLUMN} is excluded; capital cannot be keyed on it"]
    categories = block.get("categories")
    labels = [c.get("label") for c in categories if isinstance(c, dict)] if isinstance(categories, list) else []
    labels = [label for label in labels if isinstance(label, str)]
    if not labels:
        return [], [f"persona distributions: variables.{INCOME_COLUMN}.categories has no labels"]
    return labels, []


def check_mapping_keys(keys: Sequence[str], labels: Sequence[str]) -> list[str]:
    problems: list[str] = []
    known, have = set(labels), set(keys)
    for key in keys:
        if key not in known:
            problems.append(f"{FIGURES_KEY} key {key!r} is not a {INCOME_COLUMN} label in the persona distributions")
    for label in labels:
        if label not in have:
            problems.append(f"{INCOME_COLUMN} label {label!r} from the persona distributions has no key in {FIGURES_KEY}")
    return problems


def agents_per_profile(experiments: dict) -> tuple[Optional[int], list[str]]:
    """The common agent count N of the three paired profiles."""
    profiles = experiments.get("profiles")
    if not isinstance(profiles, dict):
        return None, ["experiments: profiles must be a mapping"]
    problems: list[str] = []
    counts: dict[str, int] = {}
    for name in PROFILES:
        block = profiles.get(name)
        if not isinstance(block, dict):
            problems.append(f"experiments: profiles.{name} is missing")
            continue
        n = block.get("agents")
        if not _is_int(n) or n <= 0:
            problems.append(f"experiments: profiles.{name}.agents is {n!r}; must be a positive integer")
            continue
        counts[name] = n
    if problems:
        return None, problems
    if len(set(counts.values())) != 1:
        detail = ", ".join(f"{name}={counts[name]}" for name in PROFILES)
        return None, [f"experiments: the paired design needs the same number of agents in every profile; got {detail}"]
    return counts[PROFILES[0]], []


def make_pair_ids(fmt: Any, n: int) -> tuple[list[tuple[str, ...]], list[str]]:
    """For each index 1..n, the ids of (neutral, demographic, retail)."""
    if not _nonempty_str(fmt):
        return [], ["experiments: agent_id_format must be a non-empty string"]
    try:
        pairs = [tuple(fmt.format(profile=p, index=i) for p in PROFILES) for i in range(1, n + 1)]
    except (KeyError, IndexError, ValueError) as exc:
        return [], [f"experiments: agent_id_format {fmt!r} cannot be formatted with profile and index: {exc}"]
    flat = [agent_id for pair in pairs for agent_id in pair]
    if len(set(flat)) != len(flat):
        return [], [f"experiments: agent_id_format {fmt!r} does not produce distinct ids for {', '.join(PROFILES)} 1..{n}"]
    if any(not a.strip() or _bad_label_chars(a) for a in flat):
        return [], [f"experiments: agent_id_format {fmt!r} produces empty ids or ids with control characters"]
    return pairs, []


def read_personas(path: Path) -> tuple[dict[str, str], list[str]]:
    """agent_id -> household_income from the persona table."""
    try:
        text = path.read_bytes().decode("utf-8")
    except FileNotFoundError:
        return {}, [f"persona table {path} does not exist (run sinopac/experiment/sample_personas.py first)"]
    except (OSError, UnicodeDecodeError) as exc:
        return {}, [f"cannot read persona table {path}: {exc}"]
    try:
        rows = list(csv.reader(io.StringIO(text, newline="")))
    except csv.Error as exc:
        return {}, [f"cannot parse persona table {path}: {exc}"]
    if not rows:
        return {}, [f"persona table {path} is empty"]
    header = rows[0]
    missing = [c for c in (ID_COLUMN, INCOME_COLUMN) if c not in header]
    if missing:
        return {}, [f"persona table {path} has no column {', '.join(missing)}"]
    id_col, income_col = header.index(ID_COLUMN), header.index(INCOME_COLUMN)
    problems: list[str] = []
    incomes: dict[str, str] = {}
    for lineno, row in enumerate(rows[1:], start=2):
        if len(row) != len(header):
            problems.append(f"persona table line {lineno} has {len(row)} fields; the header has {len(header)}")
            continue
        agent_id = row[id_col]
        if agent_id in incomes:
            problems.append(f"persona table line {lineno}: agent_id {agent_id!r} appears more than once")
            continue
        incomes[agent_id] = row[income_col]
    return incomes, problems


def check_personas(incomes: dict[str, str], demographic_ids: Optional[Sequence[str]],
                   mapping_keys: Sequence[str]) -> list[str]:
    """demographic_ids is None when N could not be determined; the id
    checks are then skipped and only the labels are checked."""
    problems: list[str] = []
    if demographic_ids is not None:
        expected = set(demographic_ids)
        absent = [a for a in demographic_ids if a not in incomes]
        if absent:
            problems.append(f"persona table has no row for {_list_ids(absent)} (re-run sinopac/experiment/sample_personas.py)")
        extra = [a for a in incomes if a not in expected]
        if extra:
            problems.append(
                f"persona table has rows that are not {PERSONA_PROFILE} agents 1..{len(demographic_ids)} "
                f"in experiments.yaml: {_list_ids(extra)}"
            )
    keys = set(mapping_keys)
    unmapped: dict[str, list[str]] = {}
    for agent_id, label in incomes.items():
        if label not in keys:
            unmapped.setdefault(label, []).append(agent_id)
    for label, ids in unmapped.items():
        problems.append(f"persona table {INCOME_COLUMN} {label!r} (agents {_list_ids(ids)}) is not a key of {FIGURES_KEY}")
    return problems


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_plan(
    capital_path: Path = DEFAULT_CAPITAL_PATH,
    experiments_path: Path = DEFAULT_EXPERIMENTS_PATH,
    distributions_path: Path = DEFAULT_DISTRIBUTIONS_PATH,
    market_path: Path = DEFAULT_MARKET_PATH,
    personas_path: Optional[Path] = None,
    out_path: Optional[Path] = None,
) -> Plan:
    """Read and validate every input. Raises ValidationFailed listing all
    problems; never writes anything."""
    problems: list[str] = []
    capital_path = Path(capital_path)

    cap = load_capital_yaml(capital_path, problems)
    experiments = _load_yaml(Path(experiments_path), problems)
    dist = _load_yaml(Path(distributions_path), problems)
    market = _load_yaml(Path(market_path), problems)

    # --- cutoff -----------------------------------------------------------------
    cutoff: Optional[date] = None
    if market is not None:
        cutoff = _parse_date(market.get("backtest_start"))
        if cutoff is None:
            problems.append(f"market: backtest_start {market.get('backtest_start')!r} is not a YYYY-MM-DD date")

    # --- capital config ---------------------------------------------------------
    rule: Optional[CapitalRule] = None
    if cap is not None:
        rule, cap_problems = check_capital_config(cap, cutoff)
        problems.extend(cap_problems)
        if personas_path is None:
            if _nonempty_str(cap.get("personas_path")):
                personas_path = _resolve(cap["personas_path"])
            else:
                problems.append("personas_path is missing (set it in the capital config or pass --personas)")
        if out_path is None:
            if _nonempty_str(cap.get("table_path")):
                out_path = _resolve(cap["table_path"])
            else:
                problems.append("table_path is missing (set it in the capital config or pass --out)")
    if out_path is not None and Path(out_path).suffix != ".csv":
        problems.append(f"output path {out_path} must end in .csv")

    # --- figure keys vs. distribution labels -------------------------------------
    if dist is not None and rule is not None and rule.keys:
        labels, label_problems = income_labels(dist)
        problems.extend(label_problems)
        if labels:
            problems.extend(check_mapping_keys(rule.keys, labels))

    # --- agents --------------------------------------------------------------------
    pair_ids: list[tuple[str, ...]] = []
    agent_id_format = ""
    if experiments is not None:
        n, n_problems = agents_per_profile(experiments)
        problems.extend(n_problems)
        agent_id_format = experiments.get("agent_id_format")
        if n is not None:
            pair_ids, id_problems = make_pair_ids(agent_id_format, n)
            problems.extend(id_problems)

    # --- persona table ---------------------------------------------------------------
    d = PROFILES.index(PERSONA_PROFILE)
    incomes: dict[str, str] = {}
    if personas_path is not None:
        incomes, persona_problems = read_personas(Path(personas_path))
        problems.extend(persona_problems)
        if not persona_problems and rule is not None:
            demographic_ids = [ids[d] for ids in pair_ids] if pair_ids else None
            problems.extend(check_personas(incomes, demographic_ids, rule.keys))

    if problems:
        raise ValidationFailed(problems)
    assert rule is not None and rule.multiplier is not None

    pairs = tuple(
        Pair(index=i, agent_ids=ids, household_income=incomes[ids[d]], amount_twd=rule.capital[incomes[ids[d]]])
        for i, ids in enumerate(pair_ids, start=1)
    )
    return Plan(
        multiplier=rule.multiplier,
        floor_twd=rule.floor,
        rule_note=rule.rule_note,
        source=dict(cap["source"]),  # type: ignore[index]
        figures=tuple(rule.figures.items()),
        capital=tuple(rule.capital.items()),
        agent_id_format=agent_id_format,
        pairs=pairs,
        capital_sha256=_sha256(capital_path),
        personas_sha256=_sha256(Path(personas_path)),  # type: ignore[arg-type]
        table_path=Path(out_path),  # type: ignore[arg-type]
    )


# --------------------------------------------------------------------------
# Rendering
# --------------------------------------------------------------------------


def table_rows(plan: Plan) -> list[list[str]]:
    rows = [list(HEADER)]
    for pair in plan.pairs:
        for agent_id in pair.agent_ids:
            rows.append([agent_id, str(pair.amount_twd)])
    return rows


def render_table(plan: Plan) -> bytes:
    buf = io.StringIO()
    writer = csv.writer(buf, quoting=csv.QUOTE_MINIMAL, lineterminator="\n")
    writer.writerows(table_rows(plan))
    return buf.getvalue().encode("utf-8")


def render_meta(plan: Plan) -> bytes:
    meta = {
        "capital_config_sha256": plan.capital_sha256,
        "personas_sha256": plan.personas_sha256,
        "rule": f"capital = {FIGURES_KEY}[label] x multiplier, rounded half up to a whole NT$; "
                f"{', '.join(PROFILES)} agent n all use demographic agent n's {INCOME_COLUMN} label",
        # A string so the decimal is recorded exactly as read.
        "multiplier": str(plan.multiplier),
        "floor_twd": plan.floor_twd,
        "rule_note": plan.rule_note,
        "source": _jsonable(plan.source),
        FIGURES_KEY: dict(plan.figures),
        "capital_by_household_income": dict(plan.capital),
        "agents_per_profile": len(plan.pairs),
        "agent_id_format": plan.agent_id_format,
        "profiles": list(PROFILES),
        "pairs": [
            {
                "index": pair.index,
                "agent_ids": list(pair.agent_ids),
                INCOME_COLUMN: pair.household_income,
                AMOUNT_COLUMN: pair.amount_twd,
            }
            for pair in plan.pairs
        ],
    }
    return (json.dumps(meta, ensure_ascii=False, indent=2) + "\n").encode("utf-8")


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def _parse_args(argv: Optional[Sequence[str]]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Assign paired starting capital to the neutral, demographic and retail agents."
    )
    parser.add_argument("--capital", type=Path, default=DEFAULT_CAPITAL_PATH,
                        help="capital YAML (default: config/capital.yaml)")
    parser.add_argument("--experiments", type=Path, default=DEFAULT_EXPERIMENTS_PATH,
                        help="experiments YAML with profiles.<name>.agents and agent_id_format")
    parser.add_argument("--distributions", type=Path, default=DEFAULT_DISTRIBUTIONS_PATH,
                        help="persona distributions YAML with the household_income labels")
    parser.add_argument("--market", type=Path, default=DEFAULT_MARKET_PATH,
                        help="market YAML with backtest_start")
    parser.add_argument("--personas", type=Path, default=None,
                        help="persona table CSV (default: personas_path in the capital file)")
    parser.add_argument("--out", type=Path, default=None,
                        help="output CSV (default: table_path in the capital file)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true",
                      help="regenerate in memory and compare with the files on disk; write nothing")
    mode.add_argument("--force", action="store_true",
                      help="overwrite even if existing rows would change or disappear")
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parse_args(argv)
    try:
        plan = build_plan(args.capital, args.experiments, args.distributions, args.market,
                          args.personas, args.out)
    except ValidationFailed as exc:
        print(f"assign_capital: refusing to build the capital table ({len(exc.problems)} problem(s)):",
              file=sys.stderr)
        for problem in exc.problems:
            print(f"  - {problem}", file=sys.stderr)
        print("No file was written.", file=sys.stderr)
        return 2

    table_path = plan.table_path
    meta_path = sidecar_path(table_path)
    new_table = render_table(plan)
    new_meta = render_meta(plan)
    old_table = _read_or_none(table_path)
    old_meta = _read_or_none(meta_path)
    n_rows = len(plan.pairs) * len(PROFILES)

    if args.check:
        stale = [str(p) for p, old, new in ((table_path, old_table, new_table), (meta_path, old_meta, new_meta))
                 if old != new]
        if stale:
            print("check failed: out of date or missing: " + ", ".join(stale))
            return 1
        print(f"check ok: {table_path} ({n_rows} agents) matches the config")
        return 0

    if old_table is None:
        _write_atomic(table_path, new_table)
        _write_atomic(meta_path, new_meta)
        print(f"wrote {table_path} ({n_rows} agents, {len(plan.pairs)} per profile) and {meta_path.name}")
        return 0

    cmp = compare_tables(old_table, new_table)
    if cmp.kind == "unchanged":
        if old_meta != new_meta:
            _write_atomic(meta_path, new_meta)
            print(f"unchanged: {table_path}; updated {meta_path.name}")
        else:
            print(f"unchanged: {table_path}")
        return 0

    if cmp.kind == "conflict" and not args.force:
        print(f"assign_capital: refusing to overwrite {table_path}: existing rows would change.", file=sys.stderr)
        if cmp.header_changed:
            print("  the column header differs", file=sys.stderr)
        if cmp.changed_ids:
            # Every id is listed: a multiplier change can touch all rows.
            print(f"  agent ids whose rows would change or disappear: {_list_ids(cmp.changed_ids, len(cmp.changed_ids))}",
                  file=sys.stderr)
        elif not cmp.header_changed:
            print("  the rows are the same but the file bytes differ (line endings or quoting)", file=sys.stderr)
        print("Re-run with --force to overwrite. No file was written.", file=sys.stderr)
        return 2

    _write_atomic(table_path, new_table)
    _write_atomic(meta_path, new_meta)
    if cmp.kind == "append":
        print(f"appended rows: {table_path} now has {n_rows} agents; existing rows unchanged")
    else:
        detail = f"; changed rows: {_list_ids(cmp.changed_ids, len(cmp.changed_ids))}" if cmp.changed_ids else ""
        print(f"overwrote {table_path} (--force){detail}")
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
