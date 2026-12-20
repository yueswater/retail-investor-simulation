# 資料取得與格式檢查

[輸入結構定義](../python/src/sinopac/input_schema.json) 列出標準化後的檔案路徑、欄位型別與唯一鍵。路徑相對於本機的 `data/`。將 `{run}` 分別替換成 `cli_sol_high` 和 `cli_terra_high`。兩組使用相同結構。

| 檢查群組 | 來源與處理 | 檔案位置 |
|---|---|---|
| `dca` | 0050 未調整日行情、現金股息 | `metadata/tej/etf_0050_*.parquet` |
| `lending` | 借券成交及餘額 | `metadata/tej/sbl_*.parquet` |
| `market` | 上市櫃個股、指數及暖身期行情 | `metadata/market/` |
| `max` | 由權息調整日報酬建立前月特徵，另由模擬快照建立可見股票集合 | `lottery_max/` |
| `ledger` | 銀行模擬產生的委託、成交、決策、公司事件及逐日餘額 | `run_records/` |

## 附錄 E 的最短重算路徑

自行取得授權後，可由 TEJ Next 匯出未調整股價（日）、現金股息、借券餘額與借券成交資訊。四份原始匯出檔的轉換選項見 `uv run python -m sinopac.etl.load_tej_benchmark --help`。若使用其他來源，可自行整理成以下兩份完整結構，無須借券檔。

- `etf_0050_daily.parquet` 每個交易日一筆，按日期遞增。研究期間為 2025-11-26 至 2026-11-26，共 242 個交易日。代碼以字串保留前導零。價格為每股新臺幣元，成交量以股計。使用未調整的收盤價和成交量加權平均價，避免重複計入股息。
- `etf_0050_cash_dividends.parquet` 以代碼與除息日為鍵。每股現金股利以元計，除息前一個交易日收盤持股決定領取資格，發放日才轉為現金。
- 日期使用 Arrow date32，金額欄位依規格使用 decimal128(18, 4)。額外欄位可保留。完成後執行下列指令，結果寫入本機 `results/report/dca_schedule_check.csv`。

```bash
uv run python -m sinopac.check_inputs --group dca
uv run python -m sinopac.report.dca_schedule_check
```

## 其他輸入

CSV 採 UTF-8 並保留欄名。交易日以 YYYYMMDD 表示，決策及呼叫紀錄的 date 使用 YYYY-MM-DD。月份為 YYYYMM。形成月須早於決策月。MAX 以日報酬小數計算。借券年費率欄位 fee_rate_pct 為百分數，計算時再除以 100。

成交帳本的 execution_price、gross_amount、commission、tax 與 net_cash_delta 以新臺幣元乘 10,000 後的整數儲存。逐日帳戶及持股表的 _twd 欄位以元計。股數以股計。公司事件表的 _e12 欄位以原值乘以 10 的 12 次方儲存。

行情無法還原代理人的決策。完整重算還要備妥相同實驗的帳本、候選清單和逐戶統計。不同模型版本或重新模擬可能產生不同結果。

## 檢查範圍

```bash
uv run python -m sinopac.check_inputs --data /path/to/data
uv run python -m sinopac.check_inputs --group ledger
```

第一行可單獨檢查其他資料夾，第二行只檢查本機帳本。未指定群組時檢查全部 35 份檔案。任何一項失敗時結束碼為 1。檢查涵蓋欄名、Parquet 實體型別、CSV 標示的日期與數值格式、主鍵缺漏及重複。仍須另行確認資料來源、單位、授權及內容正確性。請勿提交本機資料與重算輸出。
