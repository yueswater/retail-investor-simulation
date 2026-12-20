"""倉庫內所有資料夾的單一入口。

各模組不再用 ``Path(__file__).parents[n]`` 推算位置，統一由這裡取得。
倉庫根目錄依序用環境變數 ``SINOPAC_ROOT``、套件所在位置往上尋找的結果決定。
"""

from __future__ import annotations

import os
from pathlib import Path

_MARKERS = ("config/trading.yaml", "c/CMakeLists.txt")


def _find_root() -> Path:
    env = os.environ.get("SINOPAC_ROOT")
    if env:
        return Path(env).resolve()
    for parent in Path(__file__).resolve().parents:
        if all((parent / marker).exists() for marker in _MARKERS):
            return parent
    raise RuntimeError("找不到倉庫根目錄，請設定環境變數 SINOPAC_ROOT")


REPO_ROOT = _find_root()

CONFIG = REPO_ROOT / "config"
PROMPTS = REPO_ROOT / "prompts"
SQL = REPO_ROOT / "sql"

DATA = REPO_ROOT / "data"
RUN_RECORDS = DATA / "run_records"
MARKET = DATA / "metadata" / "market"
TEJ = DATA / "metadata" / "tej"
LOTTERY_DATA = DATA / "lottery_max"

RESULTS = REPO_ROOT / "results"
REPORT_RESULTS = RESULTS / "report"
IDLE_CASH_RESULTS = RESULTS / "idle_cash"
VALIDATION = REPO_ROOT / "docs" / "validation"
