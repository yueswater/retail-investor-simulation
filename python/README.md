# sinopac Python 套件

重現報告所需的資料處理、統計檢定與模擬程式。所有路徑由 `sinopac.paths` 取得，與執行位置無關。

## 安裝

套件以 uv 管理，`pyproject.toml` 與 `uv.lock` 位於倉庫根目錄。以下指令皆從根目錄執行：

```bash
uv sync                 # 即 make install
uv run pytest           # 執行全部測試
```

`dev`、`ml`、`notebooks` 皆為 dependency group，並列於 `default-groups`，`uv sync` 會一併安裝。

| 相依群組 | 內容 |
|---|---|
| `dev` | pytest |
| `ml` | scikit-learn、LightGBM、CatBoost，供閒置資金的預留額模型使用 |
| `notebooks` | JupyterLab、jupytext |

只需核心套件時，執行 `uv sync --no-group ml --no-group notebooks`。

- 執行模組一律使用 `uv run python -m sinopac.<模組>`。
- macOS 上 LightGBM 需先執行 `brew install libomp`。

## 套件結構

| 子套件 | 職責 |
|---|---|
| `sinopac.paths` | 倉庫內所有資料夾的單一入口，可由 `SINOPAC_ROOT` 覆寫 |
| `sinopac.plotting` | 中文字型與圖表共用設定 |
| `sinopac.etl` | 行情與公司事件驗證、轉成 `market.sqlite`、TEJ 基準資料轉檔 |
| `sinopac.experiment` | 人設抽樣、期初資金、計畫內回測設定、模型單價、每日帳戶重播 |
| `sinopac.bias` | 處分效果、MAX、DID、假說檢定、穩健性、結果發布 |
| `sinopac.cash` | 閒置資金模擬：固定比例、線上搜尋、EWMA、機器學習、門檻模型 |
| `sinopac.report` | 報告各表與圖的計算 |

## 常用入口

| 指令 | 作用 |
|---|---|
| `uv run python -m sinopac.bias.lottery_max` | 重算 MAX 與 MAX(5) 檢定 |
| `uv run python -m sinopac.bias.bias_scorecard` | 逐戶行為指標與組間比較 |
| `uv run python -m sinopac.bias.publish_cli_bias_results` | 從來源紀錄重發 `results/` |
| `uv run python -m sinopac.experiment.daily_accounts` | 重播每日帳戶與持股 |
| `uv run python -m sinopac.experiment.sample_personas` | 抽樣人口背景人設 |
| `uv run python -m sinopac.etl.load_market_sqlite` | 產出 `data/market.sqlite` |
| `uv run python -m sinopac.report.<模組>` | 見根目錄 README 的對照表 |

## 測試目錄

測試依子套件分置於 `tests/etl`、`tests/experiment`、`tests/bias`、`tests/cash`。統計方法以合成資料驗證；需要真實資料的測試，在資料缺漏時自動略過。
