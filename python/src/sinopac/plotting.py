"""matplotlib 共用設定：載入中文字型，統一圖表的基本樣式。"""

from __future__ import annotations

from pathlib import Path

from sinopac.paths import REPO_ROOT

FONT_DIR = REPO_ROOT / "assets" / "fonts"
FALLBACK_FAMILIES = ["Noto Sans TC", "PingFang TC", "Heiti TC", "Microsoft JhengHei", "sans-serif"]


def use_cjk_font(*extra: str) -> None:
    """載入 assets/fonts 內的 Noto Sans TC，並設為預設字型。

    資料夾沒有字型檔時，改用系統已安裝的繁體中文字型。
    """
    import matplotlib.pyplot as plt
    from matplotlib import font_manager

    for name in ("NotoSansTC-Regular.otf", *extra):
        path: Path = FONT_DIR / name
        if path.exists():
            font_manager.fontManager.addfont(str(path))
    installed = {f.name for f in font_manager.fontManager.ttflist}
    plt.rcParams["font.family"] = [name for name in FALLBACK_FAMILIES if name in installed or name == "sans-serif"]
