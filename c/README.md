# 模擬銀行與回測引擎

以 C17 實作的模擬銀行系統，涵蓋帳戶與持股、訂單撮合、帳本、公司事件、HTTP 服務，以及驅動代理人逐日決策的回測迴圈。記帳規則見報告附錄 C。

## 目錄

| 路徑 | 內容 |
|---|---|
| `include/` | 公開標頭 |
| `src/` | 函式庫原始碼 |
| `apps/` | 可執行檔進入點與資料匯出工具 |
| `tests/` | 19 個獨立測試，無外部測試框架 |
| `CMakeLists.txt` | 建置設定 |

## 函式庫分層

| 目標 | 職責 | 相依 |
|---|---|---|
| `bankcore` | 帳戶、持股、訂單、撮合、帳本、公司事件 | SQLite |
| `agentclient` | 模型呼叫（OpenAI、Anthropic、Codex CLI）、人設、預算、決策驗證 | SQLite、curl、cJSON |
| `bankhttp` | HTTP 服務、銀行 API、每日快照、回測與 checkpoint | 前兩者 |

## 可執行檔

| 檔案 | 用途 |
|---|---|
| `bank_server` | 銀行 HTTP 服務 |
| `backtest_runner` | 單一代理人的逐日決策迴圈，支援中斷續跑 |
| `fleet_runner` | 平行排程多個 `backtest_runner` |
| `agent_worker` | 單次模型呼叫 |
| `export_cli_records` | 將銀行帳本匯出為 `data/run_records/` 的 CSV |
| `lottery_monthly`、`lottery_rank` | MAX 的月內排序與可見集合排名，由 `sinopac.bias.lottery_max` 呼叫 |

## 建置與測試

```bash
cmake -S c -B build -DCMAKE_PREFIX_PATH=/opt/homebrew   # Linux 可省略 PREFIX
cmake --build build -j
ctest --test-dir build --output-on-failure
```

- 相依套件：SQLite3、libcurl、cJSON；CMake 3.20 以上。
- 執行時的相對路徑（`config/`、`prompts/`、`data/`）以倉庫根目錄為基準，須從根目錄啟動。
- 付費回測須經雙重確認，並受 `.env` 的 `MAX_TOTAL_COST_USD` 與 `MAX_REQUESTS` 上限約束。
