<p align="center">
  <img src="assets/logo/sinopac-holdings-logo.svg" alt="永豐金控" height="72" align="middle">
  &nbsp;&nbsp;
  <img src="assets/logo/times.svg" alt="×" height="28" align="middle">
  &nbsp;&nbsp;
  <img src="assets/logo/tabf-logo.svg" alt="台灣金融研訓院" height="72" align="middle">
</p>

# 永豐前瞻金融研究競賽：資料重現包

![永豐金融](https://img.shields.io/static/v1?label=永豐金融&message=前瞻金融研究競賽&color=E60012&style=flat-square&labelColor=2B2B2B)
![用途](https://img.shields.io/static/v1?label=用途&message=資料重現包&color=E60012&style=flat-square&labelColor=2B2B2B)
![C](https://img.shields.io/badge/C-17-E60012?style=flat-square&labelColor=2B2B2B)
![Python](https://img.shields.io/badge/Python-3.12%2B-E60012?style=flat-square&labelColor=2B2B2B)
![CMake](https://img.shields.io/badge/CMake-3.20%2B-E60012?style=flat-square&labelColor=2B2B2B)
![C 測試](https://img.shields.io/badge/C%20%E6%B8%AC%E8%A9%A6-19%20passed-E60012?style=flat-square&labelColor=2B2B2B)
![Python 測試](https://img.shields.io/badge/Python%20%E6%B8%AC%E8%A9%A6-458%20passed-E60012?style=flat-square&labelColor=2B2B2B)

本研究以兩個語言模型模擬臺股散戶交易，檢驗處分效果與樂透股偏好，並估計保留交割資金後再投資的損益。

**公開版包含程式、提示詞、實驗設定與合成測試。** 行情、交易帳本及逐戶試算均由使用者在本機提供。下列範例無須行情授權、模型金鑰或付費呼叫。

## 快速開始

```bash
uv sync --frozen
make notebooks
make test
make verify
```

[除息日試算](notebooks/settlement.py) 使用假設價格示範兩次扣款。只有除息前持有的部位可領股利，範例的期末報酬率應為 10%。C 測試需 C17 編譯器、CMake、SQLite、libcurl 和 cJSON。macOS 可用 `brew install cmake cjson libomp` 安裝建置工具。

## 報告與程式對照

| 報告內容 | 程式 | 本機輸入 |
|---|---|---|
| 圖 1、附錄 C | [銀行與撮合](c/README.md) | 行情與公司事件 |
| 表 1、附錄 A | [實驗設定](config/)與[提示詞](prompts/) | 人口分布與期初資金設定 |
| 表 2、3、7 與圖 3 | [偏誤檢定](python/src/sinopac/bias/) | 模擬決策、持股、候選股及權息調整報酬 |
| 圖 2 與表 4、9、10 | [績效與扣款日](python/src/sinopac/report/) | 成交、每日帳戶、基金行情及股利 |
| 表 5、6、11 | [餘款再投資](python/src/sinopac/cash/) | 現金收支、原始帳本與基金行情 |

## 資料格式與檢查

先讀 [資料取得與欄位規格](docs/inputs.md)，再依 [輸入結構定義](python/src/sinopac/input_schema.json) 整理檔案。只重算附錄 E 時，準備 0050 行情和股利兩份 Parquet 即可。

```bash
uv run python -m sinopac.check_inputs --group dca
uv run python -m sinopac.report.dca_schedule_check
```

## 完整重算

初始人設與本金可用下列指令依設定產生。

```bash
uv run python -m sinopac.experiment.sample_personas
uv run python -m sinopac.experiment.assign_capital
```

1. 依 [Python 套件說明](python/README.md) 將自行取得授權的行情放在 `data/metadata/`，將逐日帳戶與交易紀錄放在 `data/run_records/`。
2. 備妥 `data/lottery_max/` 的月報酬與候選股資料後執行 `make max`。已有逐戶偏誤指標時可執行 `make report-summary`。
3. 以 `make report-tables` 重算報告圖表，另以 `make idle-cash` 重算餘款試算。部分模組需 C++17 編譯器及 OpenMP。

完整重算須另備原實驗的模擬紀錄。請將授權資料及衍生明細留在本機。需要原始資料的整合測試會在缺少輸入時略過。
