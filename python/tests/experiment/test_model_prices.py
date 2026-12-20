"""Tests for sinopac/experiment/model_prices.py."""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import sys
from pathlib import Path

import pytest
import yaml


from sinopac.experiment import model_prices as mp  # noqa: E402

PROJECT_ROOT = REPO_ROOT
def write(tmp_path: Path, pricing) -> Path:
    path = tmp_path / "models.yaml"
    path.write_text(yaml.safe_dump({"model": "x", "pricing_by_model": pricing}), encoding="utf-8")
    return path


def test_known_model(tmp_path):
    path = write(tmp_path, {"m": {"input_usd_per_million_tokens": 0.1, "output_usd_per_million_tokens": 0.5}})
    assert mp.lookup("m", path) == (0.1, 0.5)


def test_zero_price_is_allowed(tmp_path):
    path = write(tmp_path, {"m": {"input_usd_per_million_tokens": 0, "output_usd_per_million_tokens": 0}})
    assert mp.lookup("m", path) == (0.0, 0.0)


@pytest.mark.parametrize("entry", [
    None,                                                                     # model missing
    {"input_usd_per_million_tokens": 1.0},                                    # one price missing
    {"input_usd_per_million_tokens": "1.0", "output_usd_per_million_tokens": 5.0},   # text, not a number
    {"input_usd_per_million_tokens": -1.0, "output_usd_per_million_tokens": 5.0},    # negative
    {"input_usd_per_million_tokens": float("inf"), "output_usd_per_million_tokens": 5.0},
    {"input_usd_per_million_tokens": float("nan"), "output_usd_per_million_tokens": 5.0},
    {"input_usd_per_million_tokens": True, "output_usd_per_million_tokens": 5.0},    # YAML boolean
    "1.0 5.0",                                                                # not a mapping
])
def test_unusable_entry_gives_none(tmp_path, entry):
    path = write(tmp_path, {} if entry is None else {"m": entry})
    assert mp.lookup("m", path) is None


def test_file_without_the_table(tmp_path):
    path = tmp_path / "models.yaml"
    path.write_text("model: x\n", encoding="utf-8")
    assert mp.lookup("m", path) is None


def test_main_prints_two_numbers_and_fails_closed(capsys, monkeypatch, tmp_path):
    path = write(tmp_path, {"m": {"input_usd_per_million_tokens": 1.0, "output_usd_per_million_tokens": 5.0}})
    monkeypatch.setattr(mp, "DEFAULT_MODELS_PATH", path)
    assert mp.main(["m"]) == 0
    assert capsys.readouterr().out == "1 5\n"
    assert mp.main(["unknown"]) == 1
    assert capsys.readouterr().out == ""          # nothing on stdout for the shell to pick up
    assert mp.main([]) == 2


def test_real_config_prices_every_planned_model():
    """Every model of the planned runs (config/experiments.yaml) must be priced."""
    experiments = yaml.safe_load((PROJECT_ROOT / "config" / "experiments.yaml").read_text(encoding="utf-8"))
    for run in experiments["planned_runs"].values():
        assert mp.lookup(run["model"]) is not None, run["model"]
    assert mp.lookup("gpt-6.1-terra") == (1.0, 5.0)
    assert mp.lookup("gpt-6-luna") == (0.1, 0.5)
    assert mp.lookup("claude-haiku-5-5") == (0.1, 0.5)
