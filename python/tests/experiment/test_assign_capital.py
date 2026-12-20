"""
Unit tests for sinopac/experiment/assign_capital.py.

Every test builds its own small config files under pytest's tmp_path and
writes output only there. One test reads the real config files in the
repo (read-only) and checks only structural facts that stay true when
the figures or the multiplier change.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import csv
import hashlib
import io
import json
import sys
from decimal import Decimal
from pathlib import Path

import pytest
import yaml


from sinopac.experiment import assign_capital as ac  # noqa: E402

PROJECT_ROOT = REPO_ROOT
REAL_CAPITAL = PROJECT_ROOT / "config" / "capital.yaml"
REAL_DISTRIBUTIONS = PROJECT_ROOT / "config" / "persona_distributions.yaml"
REAL_EXPERIMENTS = PROJECT_ROOT / "config" / "experiments.yaml"

# Labels shaped like the real ones (they contain commas).
LOW = "below NT$587,000"
MID = "between NT$587,000 and NT$882,000"
HIGH = "above NT$882,000"
LABELS = (LOW, MID, HIGH)
FIGURES = {LOW: 383927, MID: 701178, HIGH: 2357393}
CYCLE = (MID, LOW, HIGH)  # demographic-n draws CYCLE[(n - 1) % 3]

SOURCE = {
    "agency": "Test Agency",
    "table": "Table 3",
    "period": "2024",
    "published_date": "2025-10-31",
    "url": "https://example.org/table3",
}


# --------------------------------------------------------------------------
# Fixtures and helpers
# --------------------------------------------------------------------------


def persona_labels(n: int) -> list[str]:
    return [CYCLE[(i - 1) % len(CYCLE)] for i in range(1, n + 1)]


class Inputs:
    """A set of config files in tmp_path plus a CLI runner. The capital
    YAML is written as text so that numbers keep their exact spelling."""

    def __init__(self, root: Path, *, agents=10, counts=None, status="ready", multiplier="1",
                 floor="", rule_note='"income x multiplier"', source=None, figures=None,
                 labels=None, persona_rows=None, dist_labels=LABELS, backtest_start="2025-11-26",
                 agent_id_format="{profile}-{index:02d}") -> None:
        root.mkdir(parents=True, exist_ok=True)
        self.root = root
        self.out = root / "agent_capital.csv"
        self.personas = root / "agent_personas.csv"
        self.capital = root / "capital.yaml"
        self.experiments = root / "experiments.yaml"
        self.distributions = root / "persona_distributions.yaml"
        self.market = root / "market.yaml"

        if figures is None:
            figures = {label: str(v) for label, v in FIGURES.items()}
        source = SOURCE if source is None else source
        lines = [
            f"status: {status}",
            f"table_path: {json.dumps(str(self.out))}",
            f"personas_path: {json.dumps(str(self.personas))}",
            f"multiplier: {multiplier}",
            f"floor_twd: {floor}",
            f"rule_note: {rule_note}",
        ]
        if source != "omit":
            lines.append("source: " + json.dumps(source, ensure_ascii=False))
        lines.append("mean_disposable_income_by_household_income:")
        for label, value in figures.items():
            lines.append(f"  {json.dumps(label, ensure_ascii=False)}: {value}")
        self.capital.write_text("\n".join(lines) + "\n", encoding="utf-8")

        counts = counts or {p: agents for p in ac.PROFILES}
        self.experiments.write_text(yaml.safe_dump({
            "profiles": {p: {"agents": c} for p, c in counts.items()},
            "agent_id_format": agent_id_format,
        }, sort_keys=False), encoding="utf-8")

        self.distributions.write_text(yaml.safe_dump({
            "variables": {"household_income": {
                "status": "ready",
                "categories": [{"label": label, "weight": 1} for label in dist_labels],
            }},
        }, sort_keys=False, allow_unicode=True), encoding="utf-8")

        self.market.write_text(f"backtest_start: {backtest_start}\n", encoding="utf-8")

        if persona_rows is None:
            labels = persona_labels(counts["demographic"]) if labels is None else labels
            persona_rows = [(f"demographic-{i:02d}", label) for i, label in enumerate(labels, start=1)]
        self.write_personas(persona_rows)

    def write_personas(self, rows, header=("agent_id", "age", "household_income")) -> None:
        buf = io.StringIO()
        w = csv.writer(buf, lineterminator="\n")
        w.writerow(header)
        for row in rows:
            w.writerow((row[0], "some age", *row[1:]) if len(header) == 3 and len(row) == 2 else row)
        self.personas.write_text(buf.getvalue(), encoding="utf-8")

    @property
    def meta(self) -> Path:
        return ac.sidecar_path(self.out)

    def run(self, *extra: str) -> int:
        return ac.main([
            "--capital", str(self.capital),
            "--experiments", str(self.experiments),
            "--distributions", str(self.distributions),
            "--market", str(self.market),
            *extra,
        ])

    def plan(self) -> ac.Plan:
        return ac.build_plan(self.capital, self.experiments, self.distributions, self.market)

    def rows(self) -> list[list[str]]:
        with open(self.out, newline="", encoding="utf-8") as f:
            return list(csv.reader(f))


def problems_for(tmp_path: Path, **kwargs) -> list[str]:
    inputs = Inputs(tmp_path, **kwargs)
    with pytest.raises(ac.ValidationFailed) as excinfo:
        inputs.plan()
    assert not inputs.out.exists()
    return excinfo.value.problems


def assert_problem(problems: list[str], *fragments: str) -> None:
    assert any(all(f in p for f in fragments) for p in problems), problems


def amounts_by_id(inputs: Inputs) -> dict[str, int]:
    return {row[0]: int(row[1]) for row in inputs.rows()[1:]}


# --------------------------------------------------------------------------
# Status, refusal, all problems together
# --------------------------------------------------------------------------


def test_pending_refuses_and_writes_nothing(tmp_path, capsys):
    inputs = Inputs(tmp_path, status="pending")
    assert inputs.run() == 2
    err = capsys.readouterr().err
    assert "status is pending" in err
    assert "No file was written." in err
    assert not inputs.out.exists() and not inputs.meta.exists()


@pytest.mark.parametrize("status", ["done", "Ready", '""', "1"])
def test_invalid_status_is_rejected(tmp_path, status):
    assert_problem(problems_for(tmp_path, status=status), "status is", "pending, ready")


def test_all_problems_are_reported_together(tmp_path, capsys):
    inputs = Inputs(tmp_path, status="pending", multiplier="0", floor="1.5", rule_note='""',
                    counts={"neutral": 10, "demographic": 10, "retail": 9})
    assert inputs.run() == 2
    err = capsys.readouterr().err
    for fragment in ("status is pending", "multiplier is 0", "floor_twd", "rule_note is empty",
                     "retail=9"):
        assert fragment in err, fragment


# --------------------------------------------------------------------------
# The capital rule
# --------------------------------------------------------------------------


def test_multiplier_one_gives_the_official_figures(tmp_path):
    plan = Inputs(tmp_path, multiplier="1").plan()
    assert dict(plan.capital) == FIGURES


def test_multiplier_two_doubles_the_figures(tmp_path):
    plan = Inputs(tmp_path, multiplier="2").plan()
    assert dict(plan.capital) == {k: 2 * v for k, v in FIGURES.items()}


def test_multiplier_half_rounds_half_up(tmp_path):
    plan = Inputs(tmp_path, multiplier="0.5").plan()
    capital = dict(plan.capital)
    assert capital[LOW] == 191964      # 383927 x 0.5 = 191963.5
    assert capital[MID] == 350589      # 701178 x 0.5 exactly
    assert capital[HIGH] == 1178697    # 2357393 x 0.5 = 1178696.5


def test_decimal_multiplier_is_exact_not_binary_float(tmp_path):
    # 0.15 is 0.1499999999999999944... as a double; 10 x 0.15 = 1.5 must round to 2.
    figures = {LOW: "10", MID: "30", HIGH: "50"}
    plan = Inputs(tmp_path, multiplier="0.15", figures=figures).plan()
    assert dict(plan.capital) == {LOW: 2, MID: 5, HIGH: 8}  # 1.5, 4.5, 7.5 all round up
    assert plan.multiplier == Decimal("0.15")


def test_derive_capital_rounding_rule():
    assert ac.derive_capital(383927, Decimal("0.5")) == 191964
    assert ac.derive_capital(3, Decimal("0.5")) == 2
    assert ac.derive_capital(1, Decimal("0.49")) == 0
    assert ac.derive_capital(701178, Decimal("2.5")) == 1752945
    assert ac.derive_capital(7, Decimal("1")) == 7


def test_multiplier_accepts_underscored_int_and_decimal(tmp_path):
    assert Inputs(tmp_path / "a", multiplier="2.5").plan().multiplier == Decimal("2.5")
    assert Inputs(tmp_path / "b", multiplier="3").plan().multiplier == Decimal(3)


@pytest.mark.parametrize("multiplier, fragment", [
    ("0", "greater than 0"),
    ("0.0", "greater than 0"),
    ("-1", "greater than 0"),
    ("-0.5", "greater than 0"),
    ("true", "bool"),
    ('"1"', "str"),
    ("one", "str"),
    (".nan", "finite"),
    (".inf", "finite"),
    ("-.inf", "finite"),
    ("", "empty"),
])
def test_bad_multiplier_is_rejected(tmp_path, multiplier, fragment):
    assert_problem(problems_for(tmp_path, multiplier=multiplier), "multiplier", fragment)


@pytest.mark.parametrize("value, fragment", [
    ("383927.5", "decimal"),
    ("383927.0", "decimal"),
    ("true", "bool"),
    ('"383,927"', "str"),
    ('"383927"', "str"),
    ("", "empty"),
    ("0", "positive whole number"),
    ("-5", "positive whole number"),
])
def test_bad_official_figure_is_rejected(tmp_path, value, fragment):
    figures = {LOW: value, MID: "701178", HIGH: "2357393"}
    assert_problem(problems_for(tmp_path, figures=figures), LOW, fragment)


def test_computed_capital_below_one_is_rejected(tmp_path):
    figures = {LOW: "1", MID: "701178", HIGH: "2357393"}
    assert_problem(problems_for(tmp_path, figures=figures, multiplier="0.4"), LOW, "at least 1")


def test_int64_bound_on_scaled_capital(tmp_path):
    limit = (2**63 - 1) // 10000
    ok = {LOW: str(limit), MID: "701178", HIGH: "2357393"}
    assert dict(Inputs(tmp_path / "ok", figures=ok).plan().capital)[LOW] == limit
    over = {LOW: str(limit + 1), MID: "701178", HIGH: "2357393"}
    assert_problem(problems_for(tmp_path / "over", figures=over), LOW, "64-bit")
    # The bound applies to the computed capital, not only to the figure.
    assert_problem(problems_for(tmp_path / "mult", figures=ok, multiplier="2"), LOW, "64-bit")


# --------------------------------------------------------------------------
# Floor
# --------------------------------------------------------------------------


@pytest.mark.parametrize("floor", ["", "null", "~"])
def test_absent_floor_means_no_floor(tmp_path, floor):
    plan = Inputs(tmp_path, floor=floor).plan()
    assert plan.floor_twd is None
    assert dict(plan.capital) == FIGURES


def test_floor_satisfied(tmp_path):
    plan = Inputs(tmp_path, floor="383927").plan()  # equal to the lowest capital
    assert plan.floor_twd == 383927
    assert dict(plan.capital) == FIGURES


def test_floor_violated_is_rejected_not_raised(tmp_path):
    problems = problems_for(tmp_path, floor="500000")
    assert_problem(problems, LOW, "below floor_twd 500000")
    assert not any(MID in p or HIGH in p for p in problems), problems


def test_floor_violated_after_multiplier(tmp_path):
    assert_problem(problems_for(tmp_path, floor="383927", multiplier="0.5"), "below floor_twd")


@pytest.mark.parametrize("floor", ["0", "-1", "1.5", "true", '"100"', "1000.0"])
def test_bad_floor_is_rejected(tmp_path, floor):
    assert_problem(problems_for(tmp_path, floor=floor), "floor_twd")


# --------------------------------------------------------------------------
# rule_note and source
# --------------------------------------------------------------------------


@pytest.mark.parametrize("note", ['""', '"   "', "", "5"])
def test_empty_rule_note_is_rejected(tmp_path, note):
    assert_problem(problems_for(tmp_path, rule_note=note), "rule_note")


@pytest.mark.parametrize("field", ["agency", "table", "period", "url"])
@pytest.mark.parametrize("value", ["", "  ", None, 5])
def test_empty_source_field_is_rejected(tmp_path, field, value):
    source = dict(SOURCE, **{field: value})
    assert_problem(problems_for(tmp_path, source=source), f"source.{field}")


def test_missing_source_block_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, source="omit"), "source must be a mapping")


@pytest.mark.parametrize("published", ["2025-11-26", "2025-12-01"])
def test_published_on_or_after_backtest_start_is_rejected(tmp_path, published):
    source = dict(SOURCE, published_date=published)
    assert_problem(problems_for(tmp_path, source=source), "published_date", "not before backtest_start")


def test_published_the_day_before_backtest_start_is_accepted(tmp_path):
    Inputs(tmp_path, source=dict(SOURCE, published_date="2025-11-25")).plan()


@pytest.mark.parametrize("bad", ["2025/10/31", "2025-13-01", "October 2025", "", None])
def test_malformed_published_date_is_rejected(tmp_path, bad):
    assert_problem(problems_for(tmp_path, source=dict(SOURCE, published_date=bad)), "published_date")


def test_bad_backtest_start_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, backtest_start="soon"), "backtest_start")


# --------------------------------------------------------------------------
# Labels: figures vs. distributions vs. persona table
# --------------------------------------------------------------------------


def test_figure_key_not_in_distributions_is_rejected(tmp_path):
    figures = {LOW: "383927", MID: "701178", HIGH: "2357393", "abvoe NT$1": "5"}
    assert_problem(problems_for(tmp_path, figures=figures), "'abvoe NT$1'", "not a household_income label")


def test_distribution_label_without_figure_is_rejected(tmp_path):
    figures = {LOW: "383927", MID: "701178"}
    labels = [LOW, MID] * 5
    assert_problem(problems_for(tmp_path, figures=figures, labels=labels), HIGH, "has no key")


def test_persona_label_without_figure_is_reported_once(tmp_path):
    labels = persona_labels(10)
    labels[0] = labels[4] = "unknown bracket"
    problems = problems_for(tmp_path, labels=labels)
    hits = [p for p in problems if "'unknown bracket'" in p]
    assert len(hits) == 1, problems
    assert "demographic-01" in hits[0] and "demographic-05" in hits[0]


def test_missing_personas_file_is_rejected(tmp_path):
    inputs = Inputs(tmp_path)
    inputs.personas.unlink()
    with pytest.raises(ac.ValidationFailed) as excinfo:
        inputs.plan()
    assert_problem(excinfo.value.problems, "does not exist")


@pytest.mark.parametrize("header", [("agent_id", "age"), ("id", "age", "household_income")])
def test_personas_missing_column_is_rejected(tmp_path, header):
    inputs = Inputs(tmp_path)
    inputs.write_personas([("demographic-01", "x")], header=header)
    with pytest.raises(ac.ValidationFailed) as excinfo:
        inputs.plan()
    assert_problem(excinfo.value.problems, "has no column")


def test_personas_missing_agent_is_rejected(tmp_path):
    rows = [(f"demographic-{i:02d}", label) for i, label in enumerate(persona_labels(10), start=1)]
    del rows[6]
    assert_problem(problems_for(tmp_path, persona_rows=rows), "no row for demographic-07")


def test_personas_extra_agent_is_rejected(tmp_path):
    rows = [(f"demographic-{i:02d}", label) for i, label in enumerate(persona_labels(11), start=1)]
    assert_problem(problems_for(tmp_path, persona_rows=rows), "not demographic agents 1..10", "demographic-11")


def test_personas_duplicate_agent_is_rejected(tmp_path):
    rows = [(f"demographic-{i:02d}", label) for i, label in enumerate(persona_labels(10), start=1)]
    rows.append(("demographic-03", LOW))
    assert_problem(problems_for(tmp_path, persona_rows=rows), "demographic-03", "more than once")


# --------------------------------------------------------------------------
# Experiments: paired profiles and ids
# --------------------------------------------------------------------------


def test_unequal_profile_counts_are_rejected(tmp_path):
    problems = problems_for(tmp_path, counts={"neutral": 10, "demographic": 10, "retail": 12})
    assert_problem(problems, "same number of agents", "neutral=10, demographic=10, retail=12")


@pytest.mark.parametrize("missing", ac.PROFILES)
def test_missing_profile_is_rejected(tmp_path, missing):
    inputs = Inputs(tmp_path)
    inputs.experiments.write_text(yaml.safe_dump({
        "profiles": {p: {"agents": 10} for p in ac.PROFILES if p != missing},
        "agent_id_format": "{profile}-{index:02d}",
    }), encoding="utf-8")
    with pytest.raises(ac.ValidationFailed) as excinfo:
        inputs.plan()
    assert_problem(excinfo.value.problems, f"profiles.{missing} is missing")


@pytest.mark.parametrize("agents", [0, -1, 2.5, "10", True])
def test_agents_must_be_positive_integer(tmp_path, agents):
    inputs = Inputs(tmp_path)
    inputs.experiments.write_text(yaml.safe_dump({
        "profiles": {p: {"agents": agents} for p in ac.PROFILES},
        "agent_id_format": "{profile}-{index:02d}",
    }), encoding="utf-8")
    with pytest.raises(ac.ValidationFailed) as excinfo:
        inputs.plan()
    assert_problem(excinfo.value.problems, "agents is", "positive integer")


def test_agent_id_format_must_distinguish_profiles(tmp_path):
    assert_problem(problems_for(tmp_path, agent_id_format="agent-{index:02d}",
                                persona_rows=[(f"agent-{i:02d}", LOW) for i in range(1, 11)]),
                   "does not produce distinct ids")


def test_agent_id_format_with_unknown_field_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, agent_id_format="{profile}-{number}"), "cannot be formatted")


# --------------------------------------------------------------------------
# Output: paired property, order, bytes, determinism
# --------------------------------------------------------------------------


def test_paired_rows_share_the_demographic_agents_amount(tmp_path):
    inputs = Inputs(tmp_path, agents=10)
    assert inputs.run() == 0
    amounts = amounts_by_id(inputs)
    assert len(amounts) == 30
    for n, label in enumerate(persona_labels(10), start=1):
        expected = FIGURES[label]
        for profile in ac.PROFILES:
            assert amounts[f"{profile}-{n:02d}"] == expected, (profile, n)


def test_row_order_and_exact_bytes(tmp_path):
    inputs = Inputs(tmp_path, agents=2)
    assert inputs.run() == 0
    assert inputs.out.read_bytes() == (
        b"agent_id,initial_capital_twd\n"
        b"neutral-01,701178\n"
        b"demographic-01,701178\n"
        b"retail-01,701178\n"
        b"neutral-02,383927\n"
        b"demographic-02,383927\n"
        b"retail-02,383927\n"
    )


def test_two_runs_are_byte_identical(tmp_path):
    inputs = Inputs(tmp_path / "same")
    assert inputs.run() == 0
    table, meta = inputs.out.read_bytes(), inputs.meta.read_bytes()
    inputs.out.unlink(), inputs.meta.unlink()
    assert inputs.run() == 0
    assert inputs.out.read_bytes() == table and inputs.meta.read_bytes() == meta

    a, b = Inputs(tmp_path / "a"), Inputs(tmp_path / "b")
    assert a.run() == 0 and b.run() == 0
    assert a.out.read_bytes() == b.out.read_bytes()
    # The sidecars differ only through the absolute paths in each capital.yaml,
    # which change its hash; everything else must match.
    ma, mb = json.loads(a.meta.read_bytes()), json.loads(b.meta.read_bytes())
    ma.pop("capital_config_sha256"), mb.pop("capital_config_sha256")
    assert ma == mb


def test_rerun_same_inputs_gives_identical_files(tmp_path, capsys):
    inputs = Inputs(tmp_path)
    assert inputs.run() == 0
    table, meta = inputs.out.read_bytes(), inputs.meta.read_bytes()
    capsys.readouterr()
    assert inputs.run() == 0
    assert "unchanged" in capsys.readouterr().out
    assert inputs.out.read_bytes() == table and inputs.meta.read_bytes() == meta


def test_label_with_comma_survives_csv_round_trip(tmp_path):
    inputs = Inputs(tmp_path, agents=3)
    plan = inputs.plan()
    assert [p.household_income for p in plan.pairs] == [MID, LOW, HIGH]
    # The persona table quotes the comma labels; reading them back must give
    # the exact label, and the table must still have exactly two columns.
    assert f'"{LOW}"' in inputs.personas.read_text(encoding="utf-8")
    assert inputs.run() == 0
    assert all(len(row) == 2 for row in inputs.rows())
    meta = json.loads(inputs.meta.read_text(encoding="utf-8"))
    assert [p["household_income"] for p in meta["pairs"]] == [MID, LOW, HIGH]


# --------------------------------------------------------------------------
# Sidecar
# --------------------------------------------------------------------------


def test_sidecar_content(tmp_path):
    inputs = Inputs(tmp_path, agents=3, multiplier="0.5", floor="100000")
    assert inputs.run() == 0
    raw = inputs.meta.read_bytes()
    assert not raw.startswith(b"\xef\xbb\xbf") and raw.endswith(b"\n")
    meta = json.loads(raw.decode("utf-8"))
    assert meta["capital_config_sha256"] == hashlib.sha256(inputs.capital.read_bytes()).hexdigest()
    assert meta["personas_sha256"] == hashlib.sha256(inputs.personas.read_bytes()).hexdigest()
    assert meta["multiplier"] == "0.5"
    assert meta["floor_twd"] == 100000
    assert meta["rule_note"] == "income x multiplier"
    assert meta["source"] == SOURCE
    assert meta["mean_disposable_income_by_household_income"] == FIGURES
    assert meta["capital_by_household_income"] == {LOW: 191964, MID: 350589, HIGH: 1178697}
    assert meta["agents_per_profile"] == 3
    assert meta["agent_id_format"] == "{profile}-{index:02d}"
    assert meta["profiles"] == ["neutral", "demographic", "retail"]
    assert meta["pairs"] == [
        {"index": 1, "agent_ids": ["neutral-01", "demographic-01", "retail-01"],
         "household_income": MID, "initial_capital_twd": 350589},
        {"index": 2, "agent_ids": ["neutral-02", "demographic-02", "retail-02"],
         "household_income": LOW, "initial_capital_twd": 191964},
        {"index": 3, "agent_ids": ["neutral-03", "demographic-03", "retail-03"],
         "household_income": HIGH, "initial_capital_twd": 1178697},
    ]
    assert not any(k for k in meta if "time" in k or "date" in k)


def test_sidecar_without_floor_records_null(tmp_path):
    inputs = Inputs(tmp_path)
    assert inputs.run() == 0
    assert json.loads(inputs.meta.read_text(encoding="utf-8"))["floor_twd"] is None


# --------------------------------------------------------------------------
# Overwrite protection and --check
# --------------------------------------------------------------------------


def test_growing_agents_appends_and_keeps_first_rows(tmp_path, capsys):
    inputs = Inputs(tmp_path, agents=10)
    assert inputs.run() == 0
    before = inputs.out.read_bytes()
    Inputs(tmp_path, agents=12)
    capsys.readouterr()
    assert inputs.run() == 0
    assert "appended rows" in capsys.readouterr().out
    after = inputs.out.read_bytes()
    assert after.startswith(before)
    assert before.count(b"\n") == 31 and after.count(b"\n") == 37
    assert persona_labels(12)[10:] == [LOW, HIGH]
    assert inputs.rows()[31:] == [
        ["neutral-11", "383927"], ["demographic-11", "383927"], ["retail-11", "383927"],
        ["neutral-12", "2357393"], ["demographic-12", "2357393"], ["retail-12", "2357393"],
    ]


def test_fewer_agents_is_refused_and_names_dropped_ids(tmp_path, capsys):
    inputs = Inputs(tmp_path, agents=12)
    assert inputs.run() == 0
    before = inputs.out.read_bytes()
    Inputs(tmp_path, agents=10)
    capsys.readouterr()
    assert inputs.run() == 2
    err = capsys.readouterr().err
    for profile in ac.PROFILES:
        assert f"{profile}-11" in err and f"{profile}-12" in err
    assert "neutral-10" not in err
    assert inputs.out.read_bytes() == before


def test_changed_figure_is_refused_then_forced(tmp_path, capsys):
    inputs = Inputs(tmp_path, agents=10)
    assert inputs.run() == 0
    before = inputs.rows()
    Inputs(tmp_path, agents=10, figures={LOW: "400000", MID: "701178", HIGH: "2357393"})
    capsys.readouterr()
    assert inputs.run() == 2
    err = capsys.readouterr().err
    assert "--force" in err
    affected = [f"{p}-{n:02d}" for n, label in enumerate(persona_labels(10), start=1) if label == LOW
                for p in ac.PROFILES]
    assert affected
    line = next(l for l in err.splitlines() if "would change or disappear" in l)
    listed = line.split(": ", 1)[1].split(", ")
    assert listed == affected
    assert inputs.rows() == before
    assert inputs.run("--force") == 0
    out = capsys.readouterr().out
    assert all(a in out for a in affected)
    assert all(amounts_by_id(inputs)[a] == 400000 for a in affected)


def test_changed_multiplier_is_refused_and_names_every_id(tmp_path, capsys):
    inputs = Inputs(tmp_path, agents=20)
    assert inputs.run() == 0
    before = inputs.out.read_bytes()
    Inputs(tmp_path, agents=20, multiplier="2")
    capsys.readouterr()
    assert inputs.run() == 2
    err = capsys.readouterr().err
    line = next(l for l in err.splitlines() if "would change or disappear" in l)
    listed = line.split(": ", 1)[1].split(", ")
    assert listed == [f"{p}-{n:02d}" for n in range(1, 21) for p in ac.PROFILES]  # all 60, no "and N more"
    assert inputs.out.read_bytes() == before
    assert inputs.run("--force") == 0
    assert all(v == 2 * FIGURES[label] for v, label in
               zip(amounts_by_id(inputs).values(), [l for l in persona_labels(20) for _ in ac.PROFILES]))


def test_same_rows_different_bytes_is_refused(tmp_path, capsys):
    inputs = Inputs(tmp_path)
    assert inputs.run() == 0
    inputs.out.write_bytes(inputs.out.read_bytes().replace(b"\n", b"\r\n"))
    capsys.readouterr()
    assert inputs.run() == 2
    assert "line endings or quoting" in capsys.readouterr().err


def test_check_missing_match_and_mismatch(tmp_path, capsys):
    inputs = Inputs(tmp_path)
    assert inputs.run("--check") == 1
    assert not inputs.out.exists() and not inputs.meta.exists()
    assert inputs.run() == 0
    assert inputs.run("--check") == 0
    tampered = inputs.out.read_bytes().replace(b"neutral-01,701178", b"neutral-01,701179")
    inputs.out.write_bytes(tampered)
    assert inputs.run("--check") == 1
    assert inputs.out.read_bytes() == tampered


def test_check_detects_config_change(tmp_path):
    inputs = Inputs(tmp_path)
    assert inputs.run() == 0
    table, meta = inputs.out.read_bytes(), inputs.meta.read_bytes()
    Inputs(tmp_path, multiplier="2")
    assert inputs.run("--check") == 1
    assert inputs.out.read_bytes() == table and inputs.meta.read_bytes() == meta


def test_check_detects_stale_sidecar(tmp_path):
    inputs = Inputs(tmp_path)
    assert inputs.run() == 0
    inputs.capital.write_text(inputs.capital.read_text(encoding="utf-8") + "# note\n", encoding="utf-8")
    assert inputs.run("--check") == 1


def test_check_on_invalid_config_exits_2(tmp_path):
    assert Inputs(tmp_path, status="pending").run("--check") == 2


def test_check_and_force_are_mutually_exclusive(tmp_path):
    with pytest.raises(SystemExit):
        Inputs(tmp_path).run("--check", "--force")


def test_out_must_be_csv(tmp_path):
    inputs = Inputs(tmp_path)
    assert inputs.run("--out", str(tmp_path / "capital.txt")) == 2
    assert not (tmp_path / "capital.txt").exists()


def test_cli_out_and_personas_override_config_paths(tmp_path):
    inputs = Inputs(tmp_path / "cfg")
    other = tmp_path / "elsewhere" / "personas.csv"
    other.parent.mkdir()
    other.write_bytes(inputs.personas.read_bytes())
    inputs.personas.unlink()
    out = tmp_path / "elsewhere" / "capital.csv"
    assert inputs.run("--personas", str(other), "--out", str(out)) == 0
    assert out.exists() and ac.sidecar_path(out).exists()
    assert not inputs.out.exists()


# --------------------------------------------------------------------------
# Real config (structural facts only)
# --------------------------------------------------------------------------


def test_real_config_structure():
    problems: list[str] = []
    cap = ac.load_capital_yaml(REAL_CAPITAL, problems)
    assert not problems and isinstance(cap, dict)
    for key in ("status", "table_path", "personas_path", "multiplier", "floor_twd", "rule_note",
                "source", ac.FIGURES_KEY):
        assert key in cap, key
    assert cap["status"] in ac.STATUSES
    assert isinstance(cap["table_path"], str) and cap["table_path"].endswith(".csv")
    assert isinstance(cap["personas_path"], str)
    assert isinstance(cap["source"], dict)
    for field in ac.SOURCE_FIELDS:
        assert field in cap["source"], field

    with open(REAL_DISTRIBUTIONS, encoding="utf-8") as f:
        dist = yaml.safe_load(f)
    assert dist["table_path"] == cap["personas_path"]
    labels, label_problems = ac.income_labels(dist)
    assert not label_problems
    assert sorted(cap[ac.FIGURES_KEY]) == sorted(labels)
    assert len(set(labels)) == len(labels)

    with open(REAL_EXPERIMENTS, encoding="utf-8") as f:
        experiments = yaml.safe_load(f)
    for profile in ac.PROFILES:
        assert profile in experiments["profiles"], profile
