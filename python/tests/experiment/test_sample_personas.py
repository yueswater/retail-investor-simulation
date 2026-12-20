"""
Unit tests for sinopac/experiment/sample_personas.py.

Every test builds its own small config files under pytest's tmp_path and
writes output only there. One test reads the real config files in the
repo (read-only) and checks only structural facts that stay true after
the official numbers are filled in.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import copy
import csv
import hashlib
import io
import json
import sys
from datetime import date
from fractions import Fraction
from pathlib import Path

import pytest
import yaml


from sinopac.experiment import sample_personas as sp  # noqa: E402

PROJECT_ROOT = REPO_ROOT
REAL_DISTRIBUTIONS = PROJECT_ROOT / "config" / "persona_distributions.yaml"
REAL_EXPERIMENTS = PROJECT_ROOT / "config" / "experiments.yaml"
REAL_MARKET = PROJECT_ROOT / "config" / "market.yaml"
REAL_TEMPLATE = PROJECT_ROOT / "prompts" / "demographic.md"

BACKTEST_START = date(2025, 11, 26)


# --------------------------------------------------------------------------
# Fixtures and helpers
# --------------------------------------------------------------------------


def ready_var(unit: str = "percent", categories=None, published_date="2024-06-30") -> dict:
    if categories is None:
        categories = [("label A", 60), ("label B", 40)] if unit == "percent" else [("label A", 600), ("label B", 400)]
    return {
        "status": "ready",
        "population": "test population",
        "source": {
            "agency": "Test Agency",
            "table": "Table 1",
            "period": "2023",
            "published_date": published_date,
            "url": "https://example.org/table1",
        },
        "unit": unit,
        "categories": [{"label": label, "weight": weight} for label, weight in categories],
    }


def default_variables() -> dict:
    return {
        "age": ready_var("percent", [("between 20 and 29 years old", 20), ("between 30 and 39 years old", 30),
                                     ("between 40 and 49 years old", 50)]),
        "education": ready_var("count", [("a university degree", 3000), ("a high school diploma", 1000)]),
    }


class Inputs:
    """A set of config files in tmp_path plus a CLI runner."""

    def __init__(self, root: Path, variables: dict, agents=10, template: str | None = None,
                 backtest_start=BACKTEST_START, seed=20251126, agent_id_format="{profile}-{index:02d}",
                 out: Path | None = None) -> None:
        root.mkdir(parents=True, exist_ok=True)
        self.root = root
        self.out = out or root / "agent_personas.csv"
        self.template = root / "demographic.md"
        self.distributions = root / "persona_distributions.yaml"
        self.experiments = root / "experiments.yaml"
        self.market = root / "market.yaml"
        if template is None:
            template = "".join(f"You are {{{{{name}}}}}.\n" for name in variables)
        self.template.write_text(template, encoding="utf-8")
        self.distributions.write_text(yaml.safe_dump({
            "seed": seed,
            "template_path": str(self.template),
            "table_path": str(self.out),
            "variables": variables,
        }, sort_keys=False, allow_unicode=True), encoding="utf-8")
        self.experiments.write_text(yaml.safe_dump({
            "profiles": {"neutral": {"agents": 5}, "demographic": {"agents": agents}},
            "agent_id_format": agent_id_format,
        }, sort_keys=False), encoding="utf-8")
        self.market.write_text(yaml.safe_dump({"backtest_start": backtest_start}), encoding="utf-8")

    @property
    def meta(self) -> Path:
        return sp.sidecar_path(self.out)

    def run(self, *extra: str) -> int:
        return sp.main([
            "--distributions", str(self.distributions),
            "--experiments", str(self.experiments),
            "--market", str(self.market),
            *extra,
        ])

    def rows(self) -> list[list[str]]:
        with open(self.out, newline="", encoding="utf-8") as f:
            return list(csv.reader(f))


def problems_for(tmp_path: Path, variables: dict, **kwargs) -> list[str]:
    inputs = Inputs(tmp_path, variables, **kwargs)
    with pytest.raises(sp.ValidationFailed) as excinfo:
        sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)
    return excinfo.value.problems


def assert_problem(problems: list[str], *fragments: str) -> None:
    assert any(all(f in p for f in fragments) for p in problems), problems


# --------------------------------------------------------------------------
# Refusal while pending, exclusion
# --------------------------------------------------------------------------


def test_pending_refuses_names_variables_and_writes_nothing(tmp_path, capsys):
    variables = default_variables()
    variables["household_income"] = {"status": "pending", "categories": []}
    variables["household_type"] = {"status": "pending"}
    template = "You are {{age}}.\n{{education}}\n{{household_income}}\n{{household_type}}\n"
    inputs = Inputs(tmp_path, variables, template=template)
    assert inputs.run() == 2
    err = capsys.readouterr().err
    assert "pending: household_income, household_type" in err
    assert "No file was written" in err
    assert not inputs.out.exists()
    assert not inputs.meta.exists()


def test_excluded_variable_is_skipped(tmp_path):
    variables = default_variables()
    variables["household_type"] = {"status": "excluded", "categories": "anything, not validated"}
    template = "You are {{age}}.\nYou have {{education}}.\nYour household is {{household_type}}.\n"
    inputs = Inputs(tmp_path, variables, template=template)
    assert inputs.run() == 0
    assert inputs.rows()[0] == ["agent_id", "age", "education"]
    meta = json.loads(inputs.meta.read_text(encoding="utf-8"))
    assert meta["excluded"] == ["household_type"]
    assert "household_type" not in meta["variables"]


def test_all_excluded_is_rejected(tmp_path):
    variables = {"age": {"status": "excluded"}, "education": {"status": "excluded"}}
    assert_problem(problems_for(tmp_path, variables), "at least one")


def test_invalid_status_is_rejected(tmp_path):
    variables = default_variables()
    variables["education"]["status"] = "done"
    assert_problem(problems_for(tmp_path, variables), "variables.education.status", "'done'")


# --------------------------------------------------------------------------
# Determinism and stability of the hash-derived draws
# --------------------------------------------------------------------------


def test_two_runs_are_byte_identical(tmp_path):
    a = Inputs(tmp_path / "a", default_variables())
    b = Inputs(tmp_path / "b", default_variables())
    assert a.run() == 0 and b.run() == 0
    assert a.out.read_bytes() == b.out.read_bytes()
    # The sidecars differ only if the distributions files differ; here the
    # files differ in their absolute paths, so compare everything else.
    meta_a = json.loads(a.meta.read_text(encoding="utf-8"))
    meta_b = json.loads(b.meta.read_text(encoding="utf-8"))
    meta_a.pop("distributions_sha256"), meta_b.pop("distributions_sha256")
    assert meta_a == meta_b


def test_rerun_same_inputs_gives_identical_files(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run() == 0
    table, meta = inputs.out.read_bytes(), inputs.meta.read_bytes()
    inputs.out.unlink()
    inputs.meta.unlink()
    assert inputs.run() == 0
    assert inputs.out.read_bytes() == table
    assert inputs.meta.read_bytes() == meta


def test_growing_agents_keeps_existing_rows(tmp_path, capsys):
    small = Inputs(tmp_path, default_variables(), agents=10)
    assert small.run() == 0
    before = small.out.read_bytes().splitlines(keepends=True)
    assert len(before) == 11

    Inputs(tmp_path, default_variables(), agents=25)  # rewrite configs in place
    capsys.readouterr()
    assert small.run() == 0
    assert "appended" in capsys.readouterr().out
    after = small.out.read_bytes().splitlines(keepends=True)
    assert len(after) == 26
    assert after[:11] == before
    assert json.loads(small.meta.read_text(encoding="utf-8"))["agents"] == 25


def test_adding_a_variable_leaves_other_columns_unchanged(tmp_path):
    two = default_variables()
    three = copy.deepcopy(two)
    three["household_income"] = ready_var("percent", [("low", 33.3), ("middle", 33.3), ("high", 33.4)])
    a = Inputs(tmp_path / "a", two, agents=40)
    b = Inputs(tmp_path / "b", three, agents=40)
    assert a.run() == 0 and b.run() == 0
    rows_a, rows_b = a.rows(), b.rows()
    assert rows_b[0] == ["agent_id", "age", "education", "household_income"]
    assert [r[:3] for r in rows_b] == rows_a


def test_different_seed_gives_different_table(tmp_path):
    a = Inputs(tmp_path / "a", default_variables(), agents=50, seed=1)
    b = Inputs(tmp_path / "b", default_variables(), agents=50, seed=2)
    assert a.run() == 0 and b.run() == 0
    assert a.rows() != b.rows()


def test_uniform_matches_documented_hash_rule():
    digest = hashlib.sha256(b"20251126|demographic-01|age").digest()
    expected = int.from_bytes(digest[:8], "big") >> 11
    assert sp.uniform_bits(20251126, "demographic-01", "age") == expected
    u = sp.uniform(20251126, "demographic-01", "age")
    assert 0.0 <= u < 1.0
    assert u == expected / 2**53


def test_pick_category_uses_cumulative_weight_in_config_order():
    cats = [sp.Category("a", 1), sp.Category("b", 1), sp.Category("c", 2)]
    half = 1 << 52  # u = 0.5
    assert sp.pick_category(cats, 0).label == "a"
    assert sp.pick_category(cats, (1 << 51) - 1).label == "a"  # just below 0.25
    assert sp.pick_category(cats, 1 << 51).label == "b"  # exactly 0.25
    assert sp.pick_category(cats, half - 1).label == "b"
    assert sp.pick_category(cats, half).label == "c"
    assert sp.pick_category(cats, (1 << 53) - 1).label == "c"


# --------------------------------------------------------------------------
# Units and frequencies
# --------------------------------------------------------------------------


def test_count_and_percent_normalize_to_the_same_probabilities():
    counts = [sp.Category("x", 300), sp.Category("y", 100)]
    percents = [sp.Category("x", 75.0), sp.Category("y", 25.0)]
    assert sp.probabilities(counts) == [Fraction(3, 4), Fraction(1, 4)]
    assert sp.probabilities(percents) == [Fraction(3, 4), Fraction(1, 4)]


def test_count_and_percent_tables_give_identical_draws(tmp_path):
    a = Inputs(tmp_path / "a", {"age": ready_var("count", [("young", 300), ("old", 100)])}, agents=200)
    b = Inputs(tmp_path / "b", {"age": ready_var("percent", [("young", 75), ("old", 25)])}, agents=200)
    assert a.run() == 0 and b.run() == 0
    assert a.out.read_bytes() == b.out.read_bytes()


def test_rounded_percent_within_tolerance_is_accepted(tmp_path):
    for total_off in (100.4, 99.6):
        variables = {"age": ready_var("percent", [("a", 50), ("b", total_off - 50)])}
        inputs = Inputs(tmp_path / str(total_off), variables)
        sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)


def test_percent_far_from_100_is_rejected(tmp_path):
    variables = {"age": ready_var("percent", [("a", 50), ("b", 40)])}
    assert_problem(problems_for(tmp_path, variables), "sum to 90")


def test_empirical_frequencies_match_probabilities(tmp_path):
    variables = {
        "age": ready_var("percent", [("a", 10), ("b", 20), ("c", 30), ("d", 40)]),
        "education": ready_var("count", [("x", 1), ("y", 9)]),
    }
    n = 20000
    inputs = Inputs(tmp_path, variables, agents=n)
    assert inputs.run() == 0
    rows = inputs.rows()[1:]
    assert len(rows) == n
    for col, expected in ((1, {"a": .1, "b": .2, "c": .3, "d": .4}), (2, {"x": .1, "y": .9})):
        counts: dict[str, int] = {}
        for r in rows:
            counts[r[col]] = counts.get(r[col], 0) + 1
        for label, p in expected.items():
            # standard error is at most sqrt(.25 / 20000) ~ 0.0035
            assert abs(counts.get(label, 0) / n - p) < 0.015, (label, counts)


# --------------------------------------------------------------------------
# Output format
# --------------------------------------------------------------------------


def test_labels_with_commas_quotes_and_unicode_round_trip(tmp_path):
    tricky = ['married, with "two" children', "living alone", "單身，有一位 \"室友\""]
    inputs = Inputs(tmp_path, {"household_type": ready_var("percent", list(zip(tricky, [40, 30, 30])))},
                    agents=60)
    assert inputs.run() == 0
    raw = inputs.out.read_bytes()
    assert not raw.startswith(b"\xef\xbb\xbf")
    assert b"\r" not in raw
    assert raw.endswith(b"\n")
    values = {r[1] for r in inputs.rows()[1:]}
    assert values <= set(tricky)
    assert values == set(tricky)  # 60 draws cover all three labels


def test_header_and_row_order(tmp_path):
    inputs = Inputs(tmp_path, default_variables(), agents=12)
    assert inputs.run() == 0
    rows = inputs.rows()
    assert rows[0] == ["agent_id", "age", "education"]
    assert [r[0] for r in rows[1:]] == [f"demographic-{i:02d}" for i in range(1, 13)]


def test_sidecar_content(tmp_path):
    variables = default_variables()
    variables["household_type"] = {"status": "excluded"}
    variables["age"]["source"]["published_date"] = date(2024, 6, 30)  # unquoted YAML date
    template = "{{age}}\n{{education}}\n{{household_type}}\n"
    inputs = Inputs(tmp_path, variables, agents=7, seed=42, template=template)
    assert inputs.run() == 0
    meta = json.loads(inputs.meta.read_text(encoding="utf-8"))
    assert meta["seed"] == 42
    assert meta["agents"] == 7
    assert meta["cutoff_date"] == "2025-11-26"
    assert meta["distributions_sha256"] == hashlib.sha256(inputs.distributions.read_bytes()).hexdigest()
    assert meta["excluded"] == ["household_type"]
    assert list(meta["variables"]) == ["age", "education"]
    age = meta["variables"]["age"]
    assert age["unit"] == "percent"
    assert age["source"] == {
        "agency": "Test Agency", "table": "Table 1", "period": "2023",
        "published_date": "2024-06-30", "url": "https://example.org/table1",
    }
    assert [c["weight"] for c in age["categories"]] == [20, 30, 50]
    assert [c["weight"] for c in meta["variables"]["education"]["categories"]] == [3000, 1000]
    text = inputs.meta.read_text(encoding="utf-8")
    assert "time" not in text.lower() and "generated" not in text.lower()


# --------------------------------------------------------------------------
# Cutoff date
# --------------------------------------------------------------------------


@pytest.mark.parametrize("published", ["2025-11-26", "2025-12-01", date(2025, 11, 26)])
def test_published_on_or_after_backtest_start_is_rejected(tmp_path, published):
    variables = default_variables()
    variables["age"]["source"]["published_date"] = published
    assert_problem(problems_for(tmp_path, variables), "variables.age.source.published_date", "not before")


def test_published_the_day_before_backtest_start_is_accepted(tmp_path):
    variables = default_variables()
    variables["age"]["source"]["published_date"] = "2025-11-25"
    inputs = Inputs(tmp_path, variables)
    sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)


@pytest.mark.parametrize("bad", ["", "2024-13-01", "2024/06/30", "June 2024", "2024-6-30", 2024])
def test_malformed_published_date_is_rejected(tmp_path, bad):
    variables = default_variables()
    variables["age"]["source"]["published_date"] = bad
    assert_problem(problems_for(tmp_path, variables), "variables.age.source.published_date")


# --------------------------------------------------------------------------
# Validation rules for ready variables
# --------------------------------------------------------------------------


@pytest.mark.parametrize("field", ["agency", "table", "period", "url"])
@pytest.mark.parametrize("value", ["", "   ", None])
def test_empty_source_field_is_rejected(tmp_path, field, value):
    variables = default_variables()
    variables["age"]["source"][field] = value
    assert_problem(problems_for(tmp_path, variables), f"variables.age.source.{field}", "empty")


def test_missing_source_block_is_rejected(tmp_path):
    variables = default_variables()
    del variables["age"]["source"]
    problems = problems_for(tmp_path, variables)
    assert_problem(problems, "variables.age.source")
    assert_problem(problems, "variables.age.source.published_date")


def test_empty_population_is_rejected(tmp_path):
    variables = default_variables()
    variables["age"]["population"] = ""
    assert_problem(problems_for(tmp_path, variables), "variables.age.population")


@pytest.mark.parametrize("unit", ["", "people", "Percent", None])
def test_bad_unit_is_rejected(tmp_path, unit):
    variables = default_variables()
    variables["age"]["unit"] = unit
    assert_problem(problems_for(tmp_path, variables), "variables.age.unit")


@pytest.mark.parametrize("categories", [[], [{"label": "only one", "weight": 100}], None, "a, b"])
def test_fewer_than_two_categories_is_rejected(tmp_path, categories):
    variables = default_variables()
    variables["age"]["categories"] = categories
    assert_problem(problems_for(tmp_path, variables), "variables.age.categories", "at least two")


@pytest.mark.parametrize("label", ["", "   ", None, 123])
def test_bad_label_is_rejected(tmp_path, label):
    variables = default_variables()
    variables["education"]["categories"][0]["label"] = label
    assert_problem(problems_for(tmp_path, variables), "variables.education.categories[1].label", "non-empty")


@pytest.mark.parametrize("label", ["two\nlines", "tab\there", "cr\rhere", "nul\x00", "sep x"])
def test_label_with_control_character_is_rejected(tmp_path, label):
    variables = default_variables()
    variables["education"]["categories"][1]["label"] = label
    assert_problem(problems_for(tmp_path, variables), "variables.education.categories[2].label", "control")


@pytest.mark.parametrize("label", ["{{age}}", "a {{ b", "c }} d"])
def test_label_with_braces_is_rejected(tmp_path, label):
    variables = default_variables()
    variables["education"]["categories"][1]["label"] = label
    assert_problem(problems_for(tmp_path, variables), "variables.education.categories[2].label", "{{")


@pytest.mark.parametrize("weight", [0, -5, "30", True, None, float("nan"), float("inf")])
def test_bad_weight_is_rejected(tmp_path, weight):
    variables = default_variables()
    variables["education"]["categories"][0]["weight"] = weight
    assert_problem(problems_for(tmp_path, variables), "variables.education.categories[1].weight")


def test_duplicate_label_is_rejected(tmp_path):
    variables = default_variables()
    variables["education"]["categories"][1]["label"] = variables["education"]["categories"][0]["label"]
    assert_problem(problems_for(tmp_path, variables), "duplicated within education")


def test_same_label_in_different_variables_is_fine(tmp_path):
    variables = {
        "age": ready_var("count", [("same", 1), ("other", 1)]),
        "education": ready_var("count", [("same", 1), ("else", 1)]),
    }
    inputs = Inputs(tmp_path, variables)
    sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)


def test_bad_variable_name_is_rejected(tmp_path):
    variables = {"agent_id": ready_var(), "has space": ready_var()}
    problems = problems_for(tmp_path, variables, template="x\n")
    assert_problem(problems, "'agent_id'")
    assert_problem(problems, "'has space'")


def test_all_problems_are_reported_together(tmp_path, capsys):
    variables = default_variables()
    variables["age"]["unit"] = "people"
    variables["education"]["source"]["url"] = ""
    variables["education"]["categories"][0]["weight"] = 0
    inputs = Inputs(tmp_path, variables, agents=0)
    assert inputs.run() == 2
    err = capsys.readouterr().err
    for fragment in ("variables.age.unit", "variables.education.source.url",
                     "categories[1].weight", "agents is 0"):
        assert fragment in err
    assert not inputs.out.exists()


def test_bad_seed_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, default_variables(), seed="abc"), "seed")


def test_bad_backtest_start_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, default_variables(), backtest_start="soon"), "backtest_start")


# --------------------------------------------------------------------------
# Agents and ids
# --------------------------------------------------------------------------


@pytest.mark.parametrize("agents", [0, -1, "10", True, 2.5, None])
def test_agents_must_be_positive_integer(tmp_path, agents):
    assert_problem(problems_for(tmp_path, default_variables(), agents=agents), "profiles.demographic.agents")


def test_agent_id_format_must_produce_distinct_ids(tmp_path):
    assert_problem(problems_for(tmp_path, default_variables(), agent_id_format="{profile}"), "distinct")


def test_agent_id_format_with_unknown_field_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, default_variables(), agent_id_format="{who}-{index}"),
                   "agent_id_format")


def test_more_than_99_agents_keeps_ids_distinct(tmp_path):
    inputs = Inputs(tmp_path, default_variables(), agents=120)
    assert inputs.run() == 0
    ids = [r[0] for r in inputs.rows()[1:]]
    assert ids[98:101] == ["demographic-99", "demographic-100", "demographic-101"]
    assert len(set(ids)) == 120


# --------------------------------------------------------------------------
# Template consistency
# --------------------------------------------------------------------------


def test_ready_variable_missing_from_template_is_rejected(tmp_path):
    assert_problem(problems_for(tmp_path, default_variables(), template="You are {{age}}.\n"),
                   "ready variable education", "no {{education}} placeholder")


def test_template_placeholder_not_in_config_is_rejected(tmp_path):
    template = "You are {{age}}.\nYou have {{education}}.\nYou live in {{city}}.\n"
    assert_problem(problems_for(tmp_path, default_variables(), template=template),
                   "line 3", "{{city}}", "does not name a variable")


def test_placeholder_with_spaces_is_not_silently_matched(tmp_path):
    template = "You are {{ age }}.\nYou have {{education}}.\n"
    problems = problems_for(tmp_path, default_variables(), template=template)
    assert_problem(problems, "{{ age }}")
    assert_problem(problems, "ready variable age")


def test_template_may_name_pending_and_excluded_variables(tmp_path):
    variables = default_variables()
    variables["household_type"] = {"status": "excluded"}
    template = "{{age}}\n{{education}}\n{{household_type}}\n"
    inputs = Inputs(tmp_path, variables, template=template)
    sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)


def test_excluded_and_ready_on_the_same_line_is_rejected(tmp_path):
    variables = default_variables()
    variables["household_type"] = {"status": "excluded"}
    template = "{{age}}\n{{education}} and {{household_type}}\n"
    assert_problem(problems_for(tmp_path, variables, template=template), "line 2", "excluded household_type")


def test_missing_template_file_is_rejected(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    inputs.template.unlink()
    with pytest.raises(sp.ValidationFailed) as excinfo:
        sp.build_plan(inputs.distributions, inputs.experiments, inputs.market)
    assert_problem(excinfo.value.problems, "cannot read template")


def test_cli_template_and_out_override_config_paths(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    alt_template = tmp_path / "alt.md"
    alt_template.write_text("{{age}}\n{{education}}\n", encoding="utf-8")
    alt_out = tmp_path / "sub" / "alt.csv"
    assert inputs.run("--template", str(alt_template), "--out", str(alt_out)) == 0
    assert alt_out.exists() and (tmp_path / "sub" / "alt.meta.json").exists()
    assert not inputs.out.exists()


def test_out_must_be_csv(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run("--out", str(tmp_path / "table.txt")) == 2


# --------------------------------------------------------------------------
# Overwrite protection and --check
# --------------------------------------------------------------------------


def test_identical_rerun_reports_unchanged(tmp_path, capsys):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run() == 0
    table, meta = inputs.out.read_bytes(), inputs.meta.read_bytes()
    capsys.readouterr()
    assert inputs.run() == 0
    assert "unchanged" in capsys.readouterr().out
    assert inputs.out.read_bytes() == table and inputs.meta.read_bytes() == meta


def test_fewer_agents_is_refused_and_names_dropped_ids(tmp_path, capsys):
    inputs = Inputs(tmp_path, default_variables(), agents=12)
    assert inputs.run() == 0
    before = inputs.out.read_bytes()
    Inputs(tmp_path, default_variables(), agents=10)
    capsys.readouterr()
    assert inputs.run() == 2
    err = capsys.readouterr().err
    assert "demographic-11, demographic-12" in err
    assert "demographic-10" not in err
    assert inputs.out.read_bytes() == before


def test_changed_weights_are_refused_then_forced(tmp_path, capsys):
    inputs = Inputs(tmp_path, {"age": ready_var("count", [("a", 1), ("b", 1)])}, agents=30)
    assert inputs.run() == 0
    before = inputs.rows()
    Inputs(tmp_path, {"age": ready_var("count", [("a", 1), ("b", 9)])}, agents=30)
    capsys.readouterr()
    assert inputs.run() == 2
    err = capsys.readouterr().err
    assert "--force" in err
    after_refusal = inputs.rows()
    assert after_refusal == before
    assert inputs.run("--force") == 0
    out = capsys.readouterr().out
    after = inputs.rows()
    changed = [b[0] for b, a in zip(before[1:], after[1:]) if a != b]
    assert changed  # weight 1:1 -> 1:9 moves some agents from a to b
    assert all(cid in out for cid in changed)
    assert all(cid in err for cid in changed)


def test_added_column_is_refused_as_header_change(tmp_path, capsys):
    inputs = Inputs(tmp_path, {"age": ready_var()})
    assert inputs.run() == 0
    Inputs(tmp_path, default_variables())
    capsys.readouterr()
    assert inputs.run() == 2
    assert "column header differs" in capsys.readouterr().err


def test_same_rows_different_bytes_is_refused(tmp_path, capsys):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run() == 0
    inputs.out.write_bytes(inputs.out.read_bytes().replace(b"\n", b"\r\n"))
    capsys.readouterr()
    assert inputs.run() == 2
    assert "line endings or quoting" in capsys.readouterr().err


def test_check_reports_missing_match_and_mismatch(tmp_path, capsys):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run("--check") == 1
    assert not inputs.out.exists() and not inputs.meta.exists()
    assert inputs.run() == 0
    assert inputs.run("--check") == 0
    tampered = inputs.out.read_bytes() + b"demographic-99,x,y\n"
    inputs.out.write_bytes(tampered)
    assert inputs.run("--check") == 1
    assert inputs.out.read_bytes() == tampered


def test_check_detects_stale_sidecar(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    assert inputs.run() == 0
    inputs.distributions.write_text(inputs.distributions.read_text(encoding="utf-8") + "# note\n",
                                    encoding="utf-8")
    assert inputs.run("--check") == 1


def test_check_on_invalid_config_exits_2(tmp_path):
    variables = default_variables()
    variables["age"]["status"] = "pending"
    inputs = Inputs(tmp_path, variables)
    assert inputs.run("--check") == 2


def test_check_and_force_are_mutually_exclusive(tmp_path):
    inputs = Inputs(tmp_path, default_variables())
    with pytest.raises(SystemExit):
        inputs.run("--check", "--force")


def test_compare_tables_classification():
    old = b"agent_id,age\nd-1,a\nd-2,b\n"
    assert sp.compare_tables(old, old).kind == "unchanged"
    assert sp.compare_tables(old, old + b"d-3,a\n").kind == "append"
    c = sp.compare_tables(old, b"agent_id,age\nd-1,a\nd-2,a\n")
    assert c.kind == "conflict" and c.changed_ids == ("d-2",)
    c = sp.compare_tables(old, b"agent_id,age,edu\nd-1,a,x\nd-2,b,y\n")
    assert c.kind == "conflict" and c.header_changed and c.changed_ids == ("d-1", "d-2")
    assert sp.compare_tables(b"\xff\xfe", old).kind == "conflict"


# --------------------------------------------------------------------------
# Real config (structural facts only)
# --------------------------------------------------------------------------


def test_real_config_structure():
    with open(REAL_DISTRIBUTIONS, encoding="utf-8") as f:
        dist = yaml.safe_load(f)
    assert sp._is_int(dist["seed"])
    assert isinstance(dist["template_path"], str) and isinstance(dist["table_path"], str)
    assert dist["table_path"].endswith(".csv")
    assert (PROJECT_ROOT / dist["template_path"]).resolve() == REAL_TEMPLATE.resolve()
    variables = dist["variables"]
    assert isinstance(variables, dict) and variables
    for name, block in variables.items():
        assert sp.NAME_RE.match(name), name
        assert block["status"] in sp.STATUSES, name
        for key in ("population", "source", "unit", "categories"):
            assert key in block, (name, key)
        for field in sp.SOURCE_FIELDS:
            assert field in block["source"], (name, field)
        assert isinstance(block["categories"], list), name

    template = REAL_TEMPLATE.read_text(encoding="utf-8")
    placeholders = sp.PLACEHOLDER_RE.findall(template)
    assert placeholders
    assert set(placeholders) <= set(variables)

    with open(REAL_EXPERIMENTS, encoding="utf-8") as f:
        experiments = yaml.safe_load(f)
    ids, problems = sp.make_agent_ids(experiments["agent_id_format"],
                                      experiments["profiles"]["demographic"]["agents"])
    assert problems == [] and ids

    with open(REAL_MARKET, encoding="utf-8") as f:
        market = yaml.safe_load(f)
    assert sp._parse_date(market["backtest_start"]) is not None
