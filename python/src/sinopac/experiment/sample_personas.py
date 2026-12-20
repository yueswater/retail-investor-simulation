"""
sample_personas.py
==================

Builds the background table for the "demographic" agents
(config/agent_personas.csv by default) from the official distributions in
config/persona_distributions.yaml. The table is generated once, committed,
and then read unchanged by the C backtest runner; this script is the only
thing that ever writes it.

Run from the repository root:

    python -m sinopac.experiment.sample_personas            # build or extend
    python -m sinopac.experiment.sample_personas --check    # verify, write nothing

What the script guarantees
--------------------------
1. Nothing is estimated. Every variable must carry an explicit status.
   While any variable is still ``pending`` the script refuses and writes
   nothing. ``excluded`` variables are skipped entirely. A ``ready``
   variable must name its official source (agency, table, period,
   published date, URL) and population, and its published date must be
   strictly earlier than ``backtest_start`` in config/market.yaml, so no
   agent is built from statistics that were not yet public when the
   simulation begins. All problems are collected and printed together;
   the exit status is 2 and no file is touched.

2. Each draw depends only on (seed, agent_id, variable). The category for
   agent A and variable V comes from SHA-256 of ``f"{seed}|{A}|{V}"``:
   the top 53 bits give a uniform number u in [0, 1), and the category is
   the first one (in config order) whose cumulative normalized weight
   exceeds u. The comparison is done in exact rational arithmetic. There
   is no sequential random stream, so
     * raising the number of agents only appends rows; existing agents
       keep their backgrounds;
     * adding, removing or excluding a variable does not change the other
       columns;
     * the result is identical on every platform and Python version.

3. Weights are stored as published. A table may give counts or percents
   (``unit``); the script normalizes them to probabilities itself.
   Percent tables must sum to 100 within 0.5 to allow for rounding.

4. The prompt template and the config agree. Every ready variable appears
   as a ``{{name}}`` placeholder in the template (otherwise a sampled
   variable would be silently unused), and every placeholder names a
   variable defined in the config.

5. The committed table is protected. Re-running with identical inputs
   reports "unchanged". A run that only appends rows is written. A run
   that would change or drop an existing row is refused unless --force is
   given, and the refusal names the affected agent ids.

6. Output is byte-for-byte reproducible: CSV written with the csv module
   (QUOTE_MINIMAL, "\\n" line endings, UTF-8 without BOM) plus a sidecar
   ``<table>.meta.json`` that records the seed, the SHA-256 of the
   distributions file, the agent count, the cutoff date, every ready
   variable's source block, unit, population and published weights, and
   the excluded variables. No timestamps.

Known limitation
----------------
Variables are drawn independently from their marginal distributions. Any
correlation between them in the real population (for example between age
and household income) is not reproduced. Supporting joint tables would
require extending both the config schema and this script.
"""

from __future__ import annotations
from sinopac.paths import REPO_ROOT

import argparse
import csv
import hashlib
import io
import json
import math
import os
import re
import sys
import unicodedata
from dataclasses import dataclass
from datetime import date, datetime
from fractions import Fraction
from pathlib import Path
from typing import Any, Optional, Sequence

import yaml

PROJECT_ROOT = REPO_ROOT
DEFAULT_DISTRIBUTIONS_PATH = PROJECT_ROOT / "config" / "persona_distributions.yaml"
DEFAULT_EXPERIMENTS_PATH = PROJECT_ROOT / "config" / "experiments.yaml"
DEFAULT_MARKET_PATH = PROJECT_ROOT / "config" / "market.yaml"

PROFILE = "demographic"
STATUSES = ("pending", "ready", "excluded")
UNITS = ("count", "percent")
SOURCE_FIELDS = ("agency", "table", "period", "published_date", "url")
PERCENT_TOLERANCE = 0.5
ID_COLUMN = "agent_id"

# Same character set the C template renderer accepts inside {{...}}
# (src/persona.c): lowercase letters, digits and underscore only.
NAME_RE = re.compile(r"^[a-z0-9_]+$")
PLACEHOLDER_RE = re.compile(r"\{\{(.*?)\}\}")
DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
UNIFORM_BITS = 53


# --------------------------------------------------------------------------
# Data model
# --------------------------------------------------------------------------


@dataclass(frozen=True)
class Category:
    label: str
    weight: int | float


@dataclass(frozen=True)
class Variable:
    name: str
    unit: str
    population: str
    source: dict[str, Any]
    categories: tuple[Category, ...]


@dataclass(frozen=True)
class Plan:
    """Everything needed to render the table and its sidecar."""

    seed: int
    agent_ids: tuple[str, ...]
    agent_id_format: str
    variables: tuple[Variable, ...]
    excluded: tuple[str, ...]
    cutoff: date
    distributions_sha256: str
    table_path: Path


class ValidationFailed(Exception):
    def __init__(self, problems: Sequence[str]) -> None:
        super().__init__(f"{len(problems)} problem(s)")
        self.problems = list(problems)


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------


def _resolve(path_value: str | Path) -> Path:
    """Config paths are relative to the repository root."""
    path = Path(path_value)
    return path if path.is_absolute() else PROJECT_ROOT / path


def _load_yaml(path: Path, problems: list[str]) -> Optional[dict]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = yaml.safe_load(f)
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


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _nonempty_str(value: Any) -> bool:
    return isinstance(value, str) and value.strip() != ""


def _parse_date(value: Any) -> Optional[date]:
    """Accept a YAML date or a 'YYYY-MM-DD' string; anything else is None."""
    if isinstance(value, datetime):
        return None
    if isinstance(value, date):
        return value
    if isinstance(value, str) and DATE_RE.match(value):
        try:
            return date.fromisoformat(value)
        except ValueError:
            return None
    return None


def _bad_label_chars(label: str) -> bool:
    """Control characters (Cc) and line/paragraph separators break the
    one-sentence-per-line template and the one-record-per-line CSV."""
    return any(unicodedata.category(ch) in ("Cc", "Zl", "Zp") for ch in label)


def _jsonable(value: Any) -> Any:
    if isinstance(value, date):
        return value.isoformat()
    if isinstance(value, dict):
        return {str(k): _jsonable(v) for k, v in value.items()}
    if isinstance(value, list):
        return [_jsonable(v) for v in value]
    return value


def sidecar_path(table_path: Path) -> Path:
    return table_path.with_suffix(".meta.json")


# --------------------------------------------------------------------------
# Validation
# --------------------------------------------------------------------------


def validate_variable(name: str, block: Any, cutoff: Optional[date]) -> tuple[Optional[Variable], list[str]]:
    """Check one variable whose status is 'ready'. Returns the parsed
    variable (or None) and the list of problems found."""
    where = f"variables.{name}"
    problems: list[str] = []

    if not _nonempty_str(block.get("population")):
        problems.append(f"{where}.population is empty")

    source = block.get("source")
    if not isinstance(source, dict):
        problems.append(f"{where}.source must be a mapping with {', '.join(SOURCE_FIELDS)}")
        source = {}
    for field in SOURCE_FIELDS:
        value = source.get(field)
        if field == "published_date":
            continue
        if not _nonempty_str(value):
            problems.append(f"{where}.source.{field} is empty (must be a non-empty string)")

    raw_date = source.get("published_date")
    published = _parse_date(raw_date)
    if raw_date in (None, ""):
        problems.append(f"{where}.source.published_date is empty")
    elif published is None:
        problems.append(f"{where}.source.published_date {raw_date!r} is not a valid YYYY-MM-DD date")
    elif cutoff is not None and not published < cutoff:
        problems.append(
            f"{where}.source.published_date {published.isoformat()} is not before "
            f"backtest_start {cutoff.isoformat()}; use a release that was public before the simulation begins"
        )

    unit = block.get("unit")
    if unit not in UNITS:
        problems.append(f"{where}.unit is {unit!r}; must be one of {', '.join(UNITS)}")

    raw_categories = block.get("categories")
    categories: list[Category] = []
    if not isinstance(raw_categories, list) or len(raw_categories) < 2:
        problems.append(f"{where}.categories must be a list of at least two categories")
        raw_categories = raw_categories if isinstance(raw_categories, list) else []

    seen: set[str] = set()
    for i, item in enumerate(raw_categories, start=1):
        cwhere = f"{where}.categories[{i}]"
        if not isinstance(item, dict):
            problems.append(f"{cwhere} must be a mapping with label and weight")
            continue
        label = item.get("label")
        weight = item.get("weight")
        ok = True
        if not _nonempty_str(label):
            problems.append(f"{cwhere}.label must be a non-empty string")
            ok = False
        else:
            if _bad_label_chars(label):
                problems.append(f"{cwhere}.label {label!r} contains a control character or line break")
                ok = False
            if "{{" in label or "}}" in label:
                problems.append(f"{cwhere}.label {label!r} contains '{{{{' or '}}}}'")
                ok = False
            if label in seen:
                problems.append(f"{cwhere}.label {label!r} is duplicated within {name}")
                ok = False
            seen.add(label)
        if not (_is_number(weight) and math.isfinite(weight) and weight > 0):
            problems.append(f"{cwhere}.weight {weight!r} must be a number greater than 0")
            ok = False
        if ok:
            categories.append(Category(label=label, weight=weight))

    if unit == "percent" and len(categories) == len(raw_categories) and categories:
        total = math.fsum(c.weight for c in categories)
        if abs(total - 100.0) > PERCENT_TOLERANCE:
            problems.append(
                f"{where}: percent weights sum to {total:g}, not 100 (tolerance {PERCENT_TOLERANCE})"
            )

    if problems:
        return None, problems
    return (
        Variable(
            name=name,
            unit=unit,
            population=block["population"],
            source=dict(source),
            categories=tuple(categories),
        ),
        [],
    )


def check_template(template_text: str, statuses: dict[str, str]) -> list[str]:
    """Compare the template placeholders with the config variables."""
    problems: list[str] = []
    placeholders: list[str] = []
    for lineno, line in enumerate(template_text.splitlines(), start=1):
        names = PLACEHOLDER_RE.findall(line)
        placeholders.extend(names)
        for n in names:
            if n not in statuses:
                problems.append(
                    f"template line {lineno}: placeholder {{{{{n}}}}} does not name a variable in the config"
                )
        # The runner drops a whole line when it uses an excluded variable;
        # a ready variable on that line would then be silently lost.
        line_excluded = sorted({n for n in names if statuses.get(n) == "excluded"})
        line_ready = sorted({n for n in names if statuses.get(n) == "ready"})
        if line_excluded and line_ready:
            problems.append(
                f"template line {lineno} uses excluded {', '.join(line_excluded)} together with "
                f"ready {', '.join(line_ready)}; the line would be omitted and the ready value lost"
            )
    used = set(placeholders)
    for name, status in statuses.items():
        if status == "ready" and name not in used:
            problems.append(f"ready variable {name} has no {{{{{name}}}}} placeholder in the template")
    return problems


def make_agent_ids(fmt: Any, n_agents: Any) -> tuple[tuple[str, ...], list[str]]:
    problems: list[str] = []
    if not _is_int(n_agents) or n_agents <= 0:
        problems.append(f"experiments: profiles.{PROFILE}.agents is {n_agents!r}; must be a positive integer")
    if not _nonempty_str(fmt):
        problems.append("experiments: agent_id_format must be a non-empty string")
    if problems:
        return (), problems
    try:
        ids = tuple(fmt.format(profile=PROFILE, index=i) for i in range(1, n_agents + 1))
    except (KeyError, IndexError, ValueError) as exc:
        return (), [f"experiments: agent_id_format {fmt!r} cannot be formatted with profile and index: {exc}"]
    if len(set(ids)) != len(ids):
        return (), [f"experiments: agent_id_format {fmt!r} does not produce distinct ids for 1..{n_agents}"]
    if any(not i.strip() or _bad_label_chars(i) for i in ids):
        return (), [f"experiments: agent_id_format {fmt!r} produces empty ids or ids with control characters"]
    return ids, []


def build_plan(
    distributions_path: Path = DEFAULT_DISTRIBUTIONS_PATH,
    experiments_path: Path = DEFAULT_EXPERIMENTS_PATH,
    market_path: Path = DEFAULT_MARKET_PATH,
    template_path: Optional[Path] = None,
    out_path: Optional[Path] = None,
) -> Plan:
    """Read and validate every input. Raises ValidationFailed listing all
    problems; never writes anything."""
    problems: list[str] = []
    distributions_path = Path(distributions_path)

    dist = _load_yaml(distributions_path, problems)
    experiments = _load_yaml(Path(experiments_path), problems)
    market = _load_yaml(Path(market_path), problems)

    # --- cutoff -----------------------------------------------------------
    cutoff: Optional[date] = None
    if market is not None:
        cutoff = _parse_date(market.get("backtest_start"))
        if cutoff is None:
            problems.append(f"market: backtest_start {market.get('backtest_start')!r} is not a YYYY-MM-DD date")

    # --- agents -----------------------------------------------------------
    agent_ids: tuple[str, ...] = ()
    agent_id_format = ""
    if experiments is not None:
        profiles = experiments.get("profiles")
        profile = profiles.get(PROFILE) if isinstance(profiles, dict) else None
        n_agents = profile.get("agents") if isinstance(profile, dict) else None
        agent_id_format = experiments.get("agent_id_format")
        agent_ids, id_problems = make_agent_ids(agent_id_format, n_agents)
        problems.extend(id_problems)

    if dist is None:
        raise ValidationFailed(problems)

    # --- top-level distributions keys --------------------------------------
    seed = dist.get("seed")
    if not _is_int(seed):
        problems.append(f"seed is {seed!r}; must be an integer")

    if template_path is None:
        if _nonempty_str(dist.get("template_path")):
            template_path = _resolve(dist["template_path"])
        else:
            problems.append("template_path is missing (set it in the distributions file or pass --template)")
    if out_path is None:
        if _nonempty_str(dist.get("table_path")):
            out_path = _resolve(dist["table_path"])
        else:
            problems.append("table_path is missing (set it in the distributions file or pass --out)")
    if out_path is not None and Path(out_path).suffix != ".csv":
        problems.append(f"output path {out_path} must end in .csv")

    # --- variables ----------------------------------------------------------
    raw_vars = dist.get("variables")
    statuses: dict[str, str] = {}
    ready: list[Variable] = []
    if not isinstance(raw_vars, dict) or not raw_vars:
        problems.append("variables must be a non-empty mapping")
        raw_vars = {}

    for name, block in raw_vars.items():
        if not isinstance(name, str) or not NAME_RE.match(name) or name == ID_COLUMN:
            problems.append(f"variable name {name!r} must use only lowercase letters, digits and _ and must not be {ID_COLUMN}")
            continue
        if not isinstance(block, dict):
            problems.append(f"variables.{name} must be a mapping")
            continue
        status = block.get("status")
        if status not in STATUSES:
            problems.append(f"variables.{name}.status is {status!r}; must be one of {', '.join(STATUSES)}")
            continue
        statuses[name] = status

    pending = [n for n, s in statuses.items() if s == "pending"]
    if pending:
        problems.insert(
            0,
            "variables still pending: " + ", ".join(pending)
            + " (fill each in from an official table and set status: ready, or set status: excluded)",
        )
    elif statuses and not any(s == "ready" for s in statuses.values()):
        problems.append("no variable has status ready; at least one is required")

    for name, status in statuses.items():
        if status != "ready":
            continue
        variable, var_problems = validate_variable(name, raw_vars[name], cutoff)
        problems.extend(var_problems)
        if variable is not None:
            ready.append(variable)

    # --- template -------------------------------------------------------------
    if template_path is not None:
        try:
            template_text = Path(template_path).read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            problems.append(f"cannot read template {template_path}: {exc}")
        else:
            problems.extend(check_template(template_text, statuses))

    if problems:
        raise ValidationFailed(problems)

    return Plan(
        seed=seed,
        agent_ids=agent_ids,
        agent_id_format=agent_id_format,
        variables=tuple(ready),
        excluded=tuple(n for n, s in statuses.items() if s == "excluded"),
        cutoff=cutoff,  # type: ignore[arg-type]
        distributions_sha256=hashlib.sha256(distributions_path.read_bytes()).hexdigest(),
        table_path=Path(out_path),  # type: ignore[arg-type]
    )


# --------------------------------------------------------------------------
# Sampling
# --------------------------------------------------------------------------


def uniform_bits(seed: int, agent_id: str, variable: str) -> int:
    """Integer in [0, 2**53) from SHA-256 of 'seed|agent_id|variable'."""
    digest = hashlib.sha256(f"{seed}|{agent_id}|{variable}".encode("utf-8")).digest()
    return int.from_bytes(digest[:8], "big") >> (64 - UNIFORM_BITS)


def uniform(seed: int, agent_id: str, variable: str) -> float:
    """The uniform number in [0, 1) used for one draw (exact in a double)."""
    return uniform_bits(seed, agent_id, variable) / (1 << UNIFORM_BITS)


def probabilities(categories: Sequence[Category]) -> list[Fraction]:
    """Published weights normalized to probabilities, exactly."""
    weights = [Fraction(c.weight) for c in categories]
    total = sum(weights)
    return [w / total for w in weights]


def pick_category(categories: Sequence[Category], u_bits: int) -> Category:
    """First category, in config order, whose cumulative probability
    exceeds u = u_bits / 2**53. Exact rational comparison."""
    u = Fraction(u_bits, 1 << UNIFORM_BITS)
    cumulative = Fraction(0)
    for category, p in zip(categories, probabilities(categories)):
        cumulative += p
        if u < cumulative:
            return category
    return categories[-1]  # unreachable: cumulative ends at exactly 1 > u


def draw(seed: int, agent_id: str, variable: Variable) -> str:
    return pick_category(variable.categories, uniform_bits(seed, agent_id, variable.name)).label


def sample_rows(plan: Plan) -> list[list[str]]:
    header = [ID_COLUMN] + [v.name for v in plan.variables]
    rows = [header]
    for agent_id in plan.agent_ids:
        rows.append([agent_id] + [draw(plan.seed, agent_id, v) for v in plan.variables])
    return rows


# --------------------------------------------------------------------------
# Rendering
# --------------------------------------------------------------------------


def render_table(plan: Plan) -> bytes:
    buf = io.StringIO()
    writer = csv.writer(buf, quoting=csv.QUOTE_MINIMAL, lineterminator="\n")
    writer.writerows(sample_rows(plan))
    return buf.getvalue().encode("utf-8")


def render_meta(plan: Plan) -> bytes:
    meta = {
        "profile": PROFILE,
        "seed": plan.seed,
        "distributions_sha256": plan.distributions_sha256,
        "agents": len(plan.agent_ids),
        "agent_id_format": plan.agent_id_format,
        "cutoff_date": plan.cutoff.isoformat(),
        "draw": "sha256('{seed}|{agent_id}|{variable}'), top 53 bits / 2**53, "
                "first category whose cumulative normalized weight exceeds it; variables independent",
        "variables": {
            v.name: {
                "population": v.population,
                "source": _jsonable(v.source),
                "unit": v.unit,
                "categories": [{"label": c.label, "weight": c.weight} for c in v.categories],
            }
            for v in plan.variables
        },
        "excluded": list(plan.excluded),
    }
    return (json.dumps(meta, ensure_ascii=False, indent=2) + "\n").encode("utf-8")


# --------------------------------------------------------------------------
# Overwrite protection
# --------------------------------------------------------------------------


@dataclass(frozen=True)
class Comparison:
    kind: str  # "unchanged" | "append" | "conflict"
    changed_ids: tuple[str, ...] = ()
    header_changed: bool = False


def _parse_csv(data: bytes) -> Optional[list[list[str]]]:
    try:
        return list(csv.reader(io.StringIO(data.decode("utf-8"), newline="")))
    except (UnicodeDecodeError, csv.Error):
        return None


def compare_tables(old: bytes, new: bytes) -> Comparison:
    """Classify the change from the table on disk (old) to the new one."""
    if old == new:
        return Comparison("unchanged")
    old_rows = _parse_csv(old)
    new_rows = _parse_csv(new) or []
    if not old_rows:
        return Comparison("conflict", header_changed=True)
    old_header, old_body = old_rows[0], old_rows[1:]
    new_header, new_body = new_rows[0], new_rows[1:]
    if old_header != new_header:
        return Comparison("conflict", tuple(r[0] if r else "?" for r in old_body), header_changed=True)
    changed = tuple(
        (row[0] if row else f"row {i + 2}")
        for i, row in enumerate(old_body)
        if i >= len(new_body) or new_body[i] != row
    )
    if changed:
        return Comparison("conflict", changed)
    if len(new_body) > len(old_body):
        return Comparison("append")
    # Same rows, different bytes (e.g. CRLF or different quoting).
    return Comparison("conflict", header_changed=False)


def _write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def _read_or_none(path: Path) -> Optional[bytes]:
    try:
        return path.read_bytes()
    except FileNotFoundError:
        return None


def _list_ids(ids: Sequence[str], limit: int = 50) -> str:
    shown = ", ".join(ids[:limit])
    return shown + (f" and {len(ids) - limit} more" if len(ids) > limit else "")


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def _parse_args(argv: Optional[Sequence[str]]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Sample the demographic persona table from official distributions."
    )
    parser.add_argument("--distributions", type=Path, default=DEFAULT_DISTRIBUTIONS_PATH,
                        help="persona distributions YAML (default: config/persona_distributions.yaml)")
    parser.add_argument("--experiments", type=Path, default=DEFAULT_EXPERIMENTS_PATH,
                        help="experiments YAML with profiles.demographic.agents and agent_id_format")
    parser.add_argument("--market", type=Path, default=DEFAULT_MARKET_PATH,
                        help="market YAML with backtest_start")
    parser.add_argument("--template", type=Path, default=None,
                        help="persona template (default: template_path in the distributions file)")
    parser.add_argument("--out", type=Path, default=None,
                        help="output CSV (default: table_path in the distributions file)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true",
                      help="regenerate in memory and compare with the files on disk; write nothing")
    mode.add_argument("--force", action="store_true",
                      help="overwrite even if existing rows would change or disappear")
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = _parse_args(argv)
    try:
        plan = build_plan(args.distributions, args.experiments, args.market, args.template, args.out)
    except ValidationFailed as exc:
        print(f"sample_personas: refusing to build the persona table ({len(exc.problems)} problem(s)):",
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

    if args.check:
        stale = [str(p) for p, old, new in ((table_path, old_table, new_table), (meta_path, old_meta, new_meta))
                 if old != new]
        if stale:
            print("check failed: out of date or missing: " + ", ".join(stale))
            return 1
        print(f"check ok: {table_path} ({len(plan.agent_ids)} agents) matches the config")
        return 0

    if old_table is None:
        _write_atomic(table_path, new_table)
        _write_atomic(meta_path, new_meta)
        print(f"wrote {table_path} ({len(plan.agent_ids)} agents, "
              f"{len(plan.variables)} variables) and {meta_path.name}")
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
        print(f"sample_personas: refusing to overwrite {table_path}: existing rows would change.",
              file=sys.stderr)
        if cmp.header_changed:
            print("  the column header differs (a variable was added, removed or reordered)", file=sys.stderr)
        if cmp.changed_ids:
            print(f"  agent ids whose rows would change or disappear: {_list_ids(cmp.changed_ids)}",
                  file=sys.stderr)
        elif not cmp.header_changed:
            print("  the rows are the same but the file bytes differ (line endings or quoting)",
                  file=sys.stderr)
        print("Re-run with --force to overwrite. No file was written.", file=sys.stderr)
        return 2

    _write_atomic(table_path, new_table)
    _write_atomic(meta_path, new_meta)
    if cmp.kind == "append":
        print(f"appended rows: {table_path} now has {len(plan.agent_ids)} agents; existing rows unchanged")
    else:
        detail = f"; changed rows: {_list_ids(cmp.changed_ids)}" if cmp.changed_ids else ""
        print(f"overwrote {table_path} (--force){detail}")
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
