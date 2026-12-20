# 資料重現包的常用指令。從倉庫根目錄執行。
PYTHON  ?= uv run python
BUILD   ?= build
PREFIX  ?= /opt/homebrew

.PHONY: help install build test test-c test-py report-summary report-tables max idle-cash notebooks verify clean

help:
	@echo "install        uv sync：建立 .venv 並依 uv.lock 安裝 Python 套件"
	@echo "build          用 CMake 建置 C 程式"
	@echo "test           執行 C 與 Python 測試"
	@echo "report-summary 重算圖 3 與表 3（需逐戶指標）"
	@echo "report-tables  重算報告的表與圖，輸出到 results/report/"
	@echo "max            重算 MAX 與 MAX(5) 檢定，輸出到 results/lottery_max/"
	@echo "idle-cash      重算閒置資金模擬（需 ml 選配相依套件），輸出到 results/idle_cash/"
	@echo "notebooks      執行合成資料範例"
	@echo "verify         核對公開程式檔案"

install:
	uv sync

build:
	cmake -S c -B $(BUILD) -DCMAKE_PREFIX_PATH=$(PREFIX)
	cmake --build $(BUILD) -j

test: test-c test-py

test-c: build
	ctest --test-dir $(BUILD) --output-on-failure

test-py:
	uv run pytest -q

report-summary:
	$(PYTHON) -m sinopac.report.regression_table
	$(PYTHON) -m sinopac.report.make_figure

report-tables:
	@test -f data/metadata/tej/etf_0050_daily.parquet || { echo "請先備妥授權行情及模擬帳本，詳見 README.md"; exit 1; }
	for m in product_check value_curves desc_stats design_check \
	         dca_schedule_check bank_revenue regression_table make_figure; do \
	    $(PYTHON) -m sinopac.report.$$m || exit 1; \
	done

max:
	@test -f data/lottery_max/monthly_full.csv || { echo "請先備妥 MAX 輸入檔，詳見 README.md"; exit 1; }
	$(PYTHON) -m sinopac.bias.lottery_max

idle-cash:
	@test -f data/metadata/tej/etf_0050_daily.parquet || { echo "請先備妥授權行情及模擬帳本，詳見 README.md"; exit 1; }
	$(PYTHON) -m sinopac.cash.idle_cash
	$(PYTHON) -m sinopac.cash.online_cash
	$(PYTHON) -m sinopac.cash.ewma_cash
	$(PYTHON) -m sinopac.cash.ml_cash
	$(PYTHON) -m sinopac.cash.threshold_cash

notebooks:
	$(PYTHON) notebooks/settlement.py

verify:
	shasum -a 256 -c SHA256SUMS --quiet

clean:
	rm -rf $(BUILD) .cache build.log
