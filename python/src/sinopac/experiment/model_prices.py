"""
model_prices.py
===============

Look up the API price of one model in config/models.yaml (`pricing_by_model`).

    python -m sinopac.experiment.model_prices gpt-6-luna
    -> prints "0.1 0.5"  (USD per million input tokens, USD per million output tokens)

mac.sh calls this before a paid run and passes the two numbers to the C
programs as INPUT_USD_PER_MILLION_TOKENS and OUTPUT_USD_PER_MILLION_TOKENS.
The exit status is 1, with nothing on stdout, when the model has no usable
entry: a paid run must not start with a guessed price.
"""
from __future__ import annotations
from sinopac.paths import REPO_ROOT

import math
import sys
from pathlib import Path
from typing import Optional

import yaml

PROJECT_ROOT = REPO_ROOT
DEFAULT_MODELS_PATH = PROJECT_ROOT / "config" / "models.yaml"
KEYS = ("input_usd_per_million_tokens", "output_usd_per_million_tokens")


def lookup(model: str, models_path: Path = DEFAULT_MODELS_PATH) -> Optional[tuple[float, float]]:
    """Return (input price, output price) for `model`, or None when the file
    has no entry for it or the entry is not two non-negative finite numbers."""
    config = yaml.safe_load(Path(models_path).read_text(encoding="utf-8")) or {}
    entry = (config.get("pricing_by_model") or {}).get(model)
    if not isinstance(entry, dict):
        return None
    prices = []
    for key in KEYS:
        value = entry.get(key)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None
        if not math.isfinite(value) or value < 0:
            return None
        prices.append(float(value))
    return prices[0], prices[1]


def main(argv: Optional[list[str]] = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    if len(args) != 1:
        print("usage: model_prices.py <model>", file=sys.stderr)
        return 2
    found = lookup(args[0], DEFAULT_MODELS_PATH)
    if found is None:
        print(f"no usable pricing_by_model entry for {args[0]!r} in {DEFAULT_MODELS_PATH}", file=sys.stderr)
        return 1
    print(f"{found[0]:g} {found[1]:g}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
