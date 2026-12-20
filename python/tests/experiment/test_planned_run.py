"""Tests for sinopac/experiment/planned_run.py."""
from __future__ import annotations

import copy
import sys
from pathlib import Path

import pytest
import yaml


from sinopac.experiment import model_prices as mp  # noqa: E402
from sinopac.experiment import planned_run as pr  # noqa: E402

GOOD = {
    "profiles": {"neutral": {"agents": 4}, "demographic": {"agents": 4}, "retail": {"agents": 4}},
    "planned_runs": {
        "luna_high": {"model": "gpt-6-luna", "reasoning_effort": "high", "triples": 2, "pairs_to": 4,
                      "max_cost_per_agent_usd": 0.4, "max_fleet_cost_usd": 10},
    },
}


def write(tmp_path: Path, config: dict) -> Path:
    path = tmp_path / "experiments.yaml"
    path.write_text(yaml.safe_dump(config), encoding="utf-8")
    return path


def test_settings_of_a_good_run(tmp_path):
    assert pr.settings("luna_high", write(tmp_path, GOOD)) == {
        "RUN_NAME": "luna_high", "OPENAI_MODEL": "gpt-6-luna", "OPENAI_REASONING_EFFORT": "high",
        "MAX_TOTAL_COST_USD": "0.4", "FLEET_MAX_COST_USD": "10",
        "PLANNED_TRIPLES": "2", "PLANNED_PAIRS_TO": "4",
        # triples first (all three groups, number by number), then pairs (neutral and demographic)
        "PLANNED_AGENT_LIST": "neutral-01:neutral,demographic-01:demographic,retail-01:retail,"
                              "neutral-02:neutral,demographic-02:demographic,retail-02:retail,"
                              "neutral-03:neutral,demographic-03:demographic,"
                              "neutral-04:neutral,demographic-04:demographic",
    }


@pytest.mark.parametrize("pairs_to", [2, None, "absent"])
def test_no_pairs_when_pairs_to_equals_triples_or_is_absent(tmp_path, pairs_to):
    config = copy.deepcopy(GOOD)
    if pairs_to == "absent":
        del config["planned_runs"]["luna_high"]["pairs_to"]
    else:
        config["planned_runs"]["luna_high"]["pairs_to"] = pairs_to
    found = pr.settings("luna_high", write(tmp_path, config))
    assert (found["PLANNED_TRIPLES"], found["PLANNED_PAIRS_TO"]) == ("2", "2")
    assert found["PLANNED_AGENT_LIST"] == ("neutral-01:neutral,demographic-01:demographic,retail-01:retail,"
                                           "neutral-02:neutral,demographic-02:demographic,retail-02:retail")


def test_agent_ids_beyond_99_keep_three_digits():
    assert pr.agent_list(1, 100)[-2:] == [("neutral-100", "neutral"), ("demographic-100", "demographic")]
    assert len(pr.agent_list(20, 100)) == 220 and len(pr.agent_list(10, 30)) == 70


@pytest.mark.parametrize("key,value,match", [
    ("model", None, "model"),
    ("model", "gpt 6; rm", "model"),                       # nothing unusual may reach the shell
    ("reasoning_effort", "extreme", "reasoning_effort"),
    ("triples", None, "triples"),
    ("triples", 0, "triples"),
    ("triples", 2.5, "triples"),
    ("triples", "2", "triples"),
    ("triples", True, "triples"),
    ("triples", 5, "pairs_to .4. is smaller than triples .5."),   # checked before the table size
    ("pairs_to", 0, "pairs_to"),
    ("pairs_to", 3.5, "pairs_to"),
    ("pairs_to", "4", "pairs_to"),
    ("pairs_to", 1, "smaller than triples"),
    ("pairs_to", 5, "do not cover"),                        # more agents than the tables hold
    ("agents_per_profile", 2, "no longer used"),           # the old field must not be silently ignored
    ("max_cost_per_agent_usd", 0, "max_cost_per_agent_usd"),
    ("max_cost_per_agent_usd", "2", "max_cost_per_agent_usd"),
    ("max_cost_per_agent_usd", float("nan"), "max_cost_per_agent_usd"),
    ("max_fleet_cost_usd", -1, "max_fleet_cost_usd"),
    ("max_fleet_cost_usd", None, "max_fleet_cost_usd"),
    ("max_fleet_cost_usd", 0.3, "larger than"),            # per-agent cap above the fleet cap
])
def test_bad_setting_is_refused(tmp_path, key, value, match):
    config = copy.deepcopy(GOOD)
    config["planned_runs"]["luna_high"][key] = value
    with pytest.raises(pr.PlannedRunError, match=match):
        pr.settings("luna_high", write(tmp_path, config))


def test_unknown_run_and_bad_name(tmp_path):
    path = write(tmp_path, GOOD)
    with pytest.raises(pr.PlannedRunError, match="known: luna_high"):
        pr.settings("terra_low", path)
    with pytest.raises(pr.PlannedRunError, match="letters"):
        pr.settings("../x", path)


def test_tables_must_cover_every_profile(tmp_path):
    """Retail only runs the triples, but the paired capital table needs equal
    group sizes, so every group's table must reach pairs_to."""
    config = copy.deepcopy(GOOD)
    config["profiles"]["retail"]["agents"] = 3
    with pytest.raises(pr.PlannedRunError, match="profiles.retail.agents"):
        pr.settings("luna_high", write(tmp_path, config))
    config = copy.deepcopy(GOOD)
    config["profiles"]["neutral"]["agents"] = 1
    config["planned_runs"]["luna_high"]["pairs_to"] = 2
    with pytest.raises(pr.PlannedRunError, match="profiles.neutral.agents"):
        pr.settings("luna_high", write(tmp_path, config))


def test_main_prints_nothing_on_failure(capsys, monkeypatch, tmp_path):
    monkeypatch.setattr(pr, "DEFAULT_EXPERIMENTS_PATH", write(tmp_path, GOOD))
    assert pr.main(["luna_high"]) == 0
    assert capsys.readouterr().out.splitlines()[0] == "RUN_NAME=luna_high"
    assert pr.main(["missing"]) == 1
    assert capsys.readouterr().out == ""
    assert pr.main([]) == 2


def test_real_config_matches_the_agreed_plan():
    """The plan agreed on 2026-11-28 (second version): both models at high
    effort and every number run in all three groups. Terra high with 20
    triples (60 agents), Luna high with 100 triples (300 agents), priced
    models, and fleet ceilings within the US$150 budget."""
    terra, luna = pr.settings("terra_high"), pr.settings("luna_high")
    assert (terra["OPENAI_MODEL"], terra["OPENAI_REASONING_EFFORT"]) == ("gpt-6.1-terra", "high")
    assert (terra["PLANNED_TRIPLES"], terra["PLANNED_PAIRS_TO"]) == ("20", "20")
    assert (terra["MAX_TOTAL_COST_USD"], terra["FLEET_MAX_COST_USD"]) == ("2.5", "95")
    assert (luna["OPENAI_MODEL"], luna["OPENAI_REASONING_EFFORT"]) == ("gpt-6-luna", "high")
    assert (luna["PLANNED_TRIPLES"], luna["PLANNED_PAIRS_TO"]) == ("100", "100")
    assert (luna["MAX_TOTAL_COST_USD"], luna["FLEET_MAX_COST_USD"]) == ("0.4", "50")
    assert len(terra["PLANNED_AGENT_LIST"].split(",")) == 60
    assert len(luna["PLANNED_AGENT_LIST"].split(",")) == 300
    config = yaml.safe_load(pr.DEFAULT_EXPERIMENTS_PATH.read_text(encoding="utf-8"))
    assert set(config["planned_runs"]) == {"terra_high", "luna_high"}
    assert mp.lookup(terra["OPENAI_MODEL"]) is not None and mp.lookup(luna["OPENAI_MODEL"]) is not None
    assert float(terra["FLEET_MAX_COST_USD"]) + float(luna["FLEET_MAX_COST_USD"]) <= 150


def test_real_estimated_calls_follow_the_plan():
    """estimated_calls.full_year_backtest is the planned agent count times 242."""
    config = yaml.safe_load(pr.DEFAULT_EXPERIMENTS_PATH.read_text(encoding="utf-8"))
    calls = config["estimated_calls"]
    agents = sum(len(pr.settings(name)["PLANNED_AGENT_LIST"].split(",")) for name in config["planned_runs"])
    assert calls["full_year_backtest"] == agents * calls["calls_per_agent_year"] == 87120
    assert calls["total"] == sum(v for k, v in calls.items() if k not in ("total", "calls_per_agent_year"))
