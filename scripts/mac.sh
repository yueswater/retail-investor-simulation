#!/bin/bash
# macOS 本機用的建置與執行腳本。
# 從倉庫根目錄執行。程式以 Homebrew 安裝的 sqlite、curl、cjson 建置（CMAKE_PREFIX_PATH 可覆寫）。
#
#   ./scripts/mac.sh build                              建置 C 程式
#   ./scripts/mac.sh test                               跑 C 測試與 Python 測試
#   ./scripts/mac.sh etl                                從 data/raw/market-data 重建 data/market.sqlite（含暖身期歷史價與除權息）
#   ./scripts/mac.sh dry   [天數] [agent] [profile]      DRY_RUN，不花錢，狀態放在 data/dryrun（每次清空）
#   ./scripts/mac.sh codex [天數] [agent] [profile]      用本機 Codex CLI 試跑，不打付費 API，狀態放在 data/codex（不清空，可續跑）
#   ./scripts/mac.sh real  [天數] [agent] [profile]      真實付費回測，需要 .env 裡有 OPENAI_API_KEY
#   ./scripts/mac.sh fleet [dry|codex|real] [天數] [同時幾個] [起始編號] [結束編號] [人設清單]
#                                               一次平行跑一批 agent，例如 ./scripts/mac.sh fleet codex 242 3 1 10
#                                               人設清單預設 neutral,demographic,retail；各 agent 的輸出在該模式目錄的 fleet_<agent>.log
#                                               設了 FLEET_AGENTS=id:人設,id:人設,... 時改跑這份明確清單，起始編號、結束編號與人設清單不再使用
#   ./scripts/mac.sh preflight [起始編號] [結束編號] [人設清單]
#                                               付費回測開跑前的檢查：印出模型、單價、上限與狀態目錄，確認每個 agent 都有帳戶、
#                                               期初資金與人設，並列出各組人數。不啟動銀行，也不呼叫 API。設了 FLEET_AGENTS 時檢查那份清單。
#   ./scripts/mac.sh show  [dry|codex|real] [agent]     印出該模式（預設 dry）最新一天給 agent 看的快照，與每天的決策
#   ./scripts/mac.sh reset [codex]                      不加參數：清掉真實回測的帳本與進度；加 codex：刪除 data/codex
#
#   ./scripts/mac.sh official <名字> preflight|smoke|rehearse|run [同時幾個]
#                                               正式實驗，設定讀 config/experiments.yaml 的 planned_runs（名字是 terra_high 或 luna_high）。
#                                               要跑的 agent 是三組配對（第 1 到 triples 號，三組都跑）加兩組配對
#                                               （第 triples+1 到 pairs_to 號，只跑 neutral 與 demographic）。
#                                               preflight 只檢查整份清單，不花錢；
#                                               smoke 付費跑第 1 號的三個人設各 5 天；
#                                               rehearse 用 DRY_RUN 把整份清單跑 3 天，不呼叫 API，狀態放在 data/dryrun_<名字>（每次清空）；
#                                               run 付費把整份清單跑 242 天，一次 fleet_runner，受整批上限限制。
#
# official 以外的付費指令要自己在前面加這些變數（official 會自動帶入）：
#   RUN_NAME=terra_high          這次執行的名字。real 模式的狀態放在 data/api_<名字>，dry 放 data/dryrun_<名字>，
#                                codex 放 data/codex_<名字>。不同模型一定要用不同名字，否則帳本會混在一起。
#   OPENAI_MODEL、OPENAI_REASONING_EFFORT   模型與推理強度。單價由 config/models.yaml 的 pricing_by_model 查出。
#   MAX_TOTAL_COST_USD           每個 agent 的花費上限（美元）。
#   FLEET_MAX_COST_USD           這個 RUN_NAME 整批的花費上限（美元），fleet real 一定要給。
#   FLEET_AGENTS                 （選用）fleet 與 preflight 要用的明確清單，格式 neutral-01:neutral,demographic-01:demographic,...
# 寫在指令前面的值優先於 .env 裡的同名設定。
# profile 是 neutral（不給人設）、demographic（只給個人背景，讀 config/agent_personas.csv）或 retail，預設 neutral。預設天數：dry 10、codex 20、real 242；預設 agent 是 agent1。
# 可用環境變數調整（寫在指令前面即可）：CAPITAL_TABLE_PATH=config/agent_capital.csv 使用逐個 agent 的期初資金（不設就是全部一千萬）；
# OPENAI_REASONING_EFFORT=low|medium|high|xhigh 推理強度（預設 low）；CODEX_MODEL 指定 codex 模式的模型。
# 三種模式各用一個 port（.env 的 BANK_LISTEN_PORT、+1、+2），避免別的模式留下的 bank_server 接到請求。
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="$PWD/.venv/bin:$PWD/.deps/bin:$PATH"

build() {
    cmake -S c -B build -DCMAKE_PREFIX_PATH="${CMAKE_PREFIX_PATH:-/opt/homebrew}" -Wno-dev > build.log 2>&1 \
        && cmake --build build -j >> build.log 2>&1 \
        || { echo "建置失敗，完整輸出在 build.log："; tail -30 build.log; exit 1; }
    echo "build OK"
}

# 這些設定可以寫在指令前面，優先於 .env 裡的同名設定（值不能含空白）
OVERRIDABLE="OPENAI_MODEL OPENAI_REASONING_EFFORT MAX_TOTAL_COST_USD MAX_REQUESTS REQUEST_TIMEOUT_SECONDS"
OVERRIDABLE="$OVERRIDABLE BANK_LISTEN_PORT INPUT_USD_PER_MILLION_TOKENS OUTPUT_USD_PER_MILLION_TOKENS"

load_env() {
    [ -f .env ] || { echo "找不到 .env，請先從 .env.example 複製一份"; exit 1; }
    local name kept=""
    for name in $OVERRIDABLE; do
        # printenv 只會印出已經 export 的變數，也就是寫在指令前面的那些
        if printenv "$name" > /dev/null; then
            kept="$kept $name=$(printenv "$name")"
        fi
    done
    set -a; . ./.env; set +a
    for name in $kept; do
        export "$name"
    done
}

# 各模式的狀態目錄。沒有 RUN_NAME 時：real 放 data/，dry 放 data/dryrun，codex 放 data/codex。
# 有 RUN_NAME 時：real 放 data/api_<名字>，dry 放 data/dryrun_<名字>，codex 放 data/codex_<名字>。
state_dir() {
    local name="${RUN_NAME:-}"
    case "$name" in
        *[!A-Za-z0-9_-]*) echo "RUN_NAME 只能用英數字、底線與連字號：$name" >&2; exit 1 ;;
    esac
    case "$1" in
        real)  if [ -n "$name" ]; then echo "$PWD/data/api_$name"; else echo "$PWD/data"; fi ;;
        dry)   echo "$PWD/data/dryrun${name:+_$name}" ;;
        codex) echo "$PWD/data/codex${name:+_$name}" ;;
        *) echo "未知的模式：$1（應為 dry、codex 或 real）" >&2; exit 1 ;;
    esac
}

# 從 config/models.yaml 的 pricing_by_model 查某個模型的單價，印出「輸入單價 輸出單價」（每百萬 token 的美元）。
# 查不到就不印任何東西並回傳非零。
model_prices() {
    python -m sinopac.experiment.model_prices "$1"
}

# 同一個狀態目錄只能放一種模型與推理強度的結果。agent 編號在各模型之間是共用的，混在一起會接錯帳本與進度。
refuse_mixed_run() {
    local log="$1" want="$2" found
    [ -f "$log" ] || return 0
    found=$(sqlite3 -readonly "$log" "SELECT DISTINCT model_id || ' / ' || reasoning_effort FROM experiment_log;" 2>/dev/null \
        | grep -v -x -F "$want" || true)
    if [ -n "$found" ]; then
        echo "$(dirname "$log") 裡已經有別的設定跑出來的紀錄："
        echo "$found" | sed 's/^/    /'
        echo "這次要跑的是：$want"
        echo "請換一個 RUN_NAME，不要把不同模型或推理強度的結果放在同一個目錄。"
        exit 1
    fi
}

bank_ping() {
    curl -s -o /dev/null -m 2 -X POST "http://127.0.0.1:$BANK_LISTEN_PORT/auth/login" \
        -H "Content-Type: application/json" -d '{}'
}

bank_up() {
    local log
    log="$(dirname "$BANK_DB_PATH")/bank_server.log"
    # port 已經有人回應，代表有舊的 bank_server 還在跑，它用的可能是別的帳本
    if bank_ping; then
        echo "port $BANK_LISTEN_PORT 已經有程式在回應，可能是之前留下的 bank_server。"
        echo "請先用 lsof -i :$BANK_LISTEN_PORT 找出它並關掉，再重跑。"
        exit 1
    fi
    mkdir -p "$(dirname "$BANK_DB_PATH")"
    ./build/bank_server > "$log" 2>&1 &
    BANK_PID=$!
    # 只關掉這次啟動的 bank_server
    trap 'kill $BANK_PID 2>/dev/null || true' EXIT
    for _ in $(seq 1 30); do
        kill -0 "$BANK_PID" 2>/dev/null || { echo "bank_server 啟動後就結束了，請看 $log"; exit 1; }
        if bank_ping; then
            return 0
        fi
        sleep 1
    done
    echo "bank_server 沒有啟動，請看 $log"
    exit 1
}

# 設定某個模式的環境（後端、port、狀態目錄）並檢查市場資料庫。$2 是印給使用者看的說明。
setup_mode() {
    local mode="$1" what="$2"
    local dir
    dir="$(state_dir "$mode")"
    build
    load_env
    export MARKET_DB_PATH="$PWD/data/market.sqlite"
    [ -f "$MARKET_DB_PATH" ] || { echo "找不到 data/market.sqlite，請先跑 ./scripts/mac.sh etl"; exit 1; }
    # 舊版 ETL 產出的 market.sqlite 沒有 securities 表（公司名稱），快照需要它
    sqlite3 "$MARKET_DB_PATH" "select 1 from securities limit 1" > /dev/null 2>&1 \
        || { echo "data/market.sqlite 是舊版，缺少 securities 表，請先跑 ./scripts/mac.sh etl"; exit 1; }
    # 沒有除權息表時銀行不會記股利，結果會把除息當成虧損
    sqlite3 "$MARKET_DB_PATH" "select 1 from corporate_actions limit 1" > /dev/null 2>&1 \
        || { echo "data/market.sqlite 缺少 corporate_actions 表（除權息），請先跑 ./scripts/mac.sh etl"; exit 1; }

    local base_port="${BANK_LISTEN_PORT:-8787}"
    case "$mode" in
        dry)
            # 每次清空，避免 DRY_RUN 的進度紀錄讓之後的回測跳過那些日期
            rm -rf "$dir"
            export DRY_RUN=true
            export BANK_LISTEN_PORT=$((base_port + 1))
            ;;
        codex)
            command -v codex > /dev/null \
                || { echo "找不到 codex 指令，請先安裝並登入 Codex CLI"; exit 1; }
            # 不清空 data/codex，中斷後重跑會從上次的進度接著做
            export LLM_BACKEND=codex DRY_RUN=false
            export CODEX_MODEL="${CODEX_MODEL:-gpt-6.1-terra}"
            # 試跑不需要 API 金鑰，也不開啟付費 API
            unset OPENAI_API_KEY ALLOW_REAL_API
            export BANK_LISTEN_PORT=$((base_port + 2))
            echo "=== Codex CLI 試跑：$what，model=$CODEX_MODEL，推理強度=${OPENAI_REASONING_EFFORT:-low} ==="
            echo "這是試跑結果，不能當成 API 結果報告。"
            ;;
        real)
            if [ -z "${OPENAI_API_KEY:-}" ]; then
                # preflight 只檢查設定，不呼叫 API，所以金鑰是空的也繼續往下檢查
                [ "${PREFLIGHT:-}" = 1 ] || { echo ".env 裡的 OPENAI_API_KEY 是空的"; exit 1; }
                echo "注意：.env 裡的 OPENAI_API_KEY 是空的，付費回測還不能跑。"
            fi
            # 真實回測一律走付費 API，不受 .env 裡的 LLM_BACKEND 影響
            unset LLM_BACKEND
            export DRY_RUN=false ALLOW_REAL_API=true
            export BANK_LISTEN_PORT="$base_port"
            export OPENAI_MODEL="${OPENAI_MODEL:-gpt-6.1-terra}"
            export OPENAI_REASONING_EFFORT="${OPENAI_REASONING_EFFORT:-low}"
            # 單價用來算每次呼叫的花費與預算上限。模型不同單價就不同，所以一定要查得到。
            if [ -z "${INPUT_USD_PER_MILLION_TOKENS:-}" ] || [ -z "${OUTPUT_USD_PER_MILLION_TOKENS:-}" ]; then
                local prices
                prices=$(model_prices "$OPENAI_MODEL") \
                    || { echo "config/models.yaml 的 pricing_by_model 裡沒有 $OPENAI_MODEL 的單價，請先補上"; exit 1; }
                export INPUT_USD_PER_MILLION_TOKENS="${prices%% *}"
                export OUTPUT_USD_PER_MILLION_TOKENS="${prices##* }"
            fi
            refuse_mixed_run "$dir/experiment_log.sqlite" "$OPENAI_MODEL / $OPENAI_REASONING_EFFORT"
            echo "=== 真實付費回測：$what ==="
            echo "模型 $OPENAI_MODEL，推理強度 $OPENAI_REASONING_EFFORT"
            echo "單價（美元／每百萬 token）：輸入 $INPUT_USD_PER_MILLION_TOKENS，輸出 $OUTPUT_USD_PER_MILLION_TOKENS"
            echo "每個 agent 的花費上限（美元）：${MAX_TOTAL_COST_USD:-1.00}"
            echo "狀態目錄：$dir"
            ;;
    esac
    export BANK_BASE_URL="http://127.0.0.1:$BANK_LISTEN_PORT"
    export BANK_DB_PATH="$dir/bank.sqlite"
    export STATE_DB_PATH="$dir/backtest_state.sqlite"
    export EXPERIMENT_LOG_DB_PATH="$dir/experiment_log.sqlite"
    if [ -n "${CAPITAL_TABLE_PATH:-}" ]; then
        echo "期初資金：依 $CAPITAL_TABLE_PATH"
    else
        echo "期初資金：所有 agent 都是 10,000,000（對照設定）"
    fi
}

run() {
    local mode="$1" days="$2" agent="$3" profile="$4"
    setup_mode "$mode" "$days 天，agent=$agent，profile=$profile"
    # 從 AGENT_ACCOUNTS（id:密碼,id:密碼）找出這個 agent 的密碼
    AGENT_PASSWORD=$(echo "$AGENT_ACCOUNTS" | tr ',' '\n' | awk -F: -v a="$agent" '$1==a {print $2}')
    [ -n "$AGENT_PASSWORD" ] || { echo ".env 的 AGENT_ACCOUNTS 裡沒有 $agent"; exit 1; }
    export AGENT_PASSWORD

    bank_up
    ./build/backtest_runner "$agent" "$days" "$profile"
    echo "決策紀錄：$EXPERIMENT_LOG_DB_PATH"
    echo "每天的快照：$STATE_DB_PATH（backtest_prompt_log 表），可用 ./scripts/mac.sh show $mode $agent 查看"
}

# 把 id:人設,id:人設,... 的清單印成「N 個 agent（neutral a、demographic b、retail c）」
agent_list_summary() {
    echo "$1" | tr ',' '\n' | awk -F: 'NF { n++; c[$2]++ }
        END { printf "%d 個 agent（neutral %d、demographic %d、retail %d）", n, c["neutral"], c["demographic"], c["retail"] }'
}

# 一次平行跑一批 agent。排程與子行程管理由 C 寫的 build/fleet_runner 負責，這裡只準備環境。
# 設了 FLEET_AGENTS（id:人設,id:人設,...）時跑那份明確清單，否則跑第 from 到 to 號的 profiles 各組。
fleet() {
    local mode="$1" days="$2" jobs="$3" from="${4:-}" to="${5:-}" profiles="${6:-}"
    local agents="${FLEET_AGENTS:-}" what
    local -a chosen
    # 預算上限是每個 agent 各自算的，整批的上限要另外給。付費模式不給就不跑。
    if [ "$mode" = real ] && [ -z "${FLEET_MAX_COST_USD:-}" ]; then
        echo "fleet real 需要 FLEET_MAX_COST_USD（這個 RUN_NAME 整批最多花幾美元），例如 FLEET_MAX_COST_USD=38"
        exit 1
    fi
    if [ -n "$agents" ]; then
        chosen=(--agents "$agents")
        what="$days 天，明確清單 $(agent_list_summary "$agents")，同時 $jobs 個"
    else
        chosen=(--profiles "$profiles" --from "$from" --to "$to")
        what="$days 天，第 $from 到 $to 號，人設 $profiles，同時 $jobs 個"
    fi
    setup_mode "$mode" "$what"
    bank_up
    if [ -n "${FLEET_MAX_COST_USD:-}" ]; then
        echo "整批花費上限（美元）：$FLEET_MAX_COST_USD，含這個目錄先前已花的金額"
        ./build/fleet_runner --days "$days" --jobs "$jobs" "${chosen[@]}" \
            --log-dir "$(state_dir "$mode")" --max-fleet-cost-usd "$FLEET_MAX_COST_USD"
    else
        ./build/fleet_runner --days "$days" --jobs "$jobs" "${chosen[@]}" \
            --log-dir "$(state_dir "$mode")"
    fi
    echo "決策紀錄：$EXPERIMENT_LOG_DB_PATH"
}

# 付費回測開跑前的檢查：印出會用到的模型、單價、上限與狀態目錄，並確認每個 agent 都有帳戶、期初資金與人設。
# 設了 FLEET_AGENTS 時檢查那份清單，否則檢查第 from 到 to 號的 profiles 各組。不啟動銀行，也不呼叫 API。
preflight() {
    local from="${1:-}" to="${2:-}" profiles="${3:-}"
    PREFLIGHT=1 setup_mode real "只檢查設定，不呼叫 API"
    if [ -n "${FLEET_MAX_COST_USD:-}" ]; then
        echo "整批花費上限（美元）：$FLEET_MAX_COST_USD"
    else
        echo "注意：沒有設定 FLEET_MAX_COST_USD，fleet real 會拒絕執行。"
    fi
    local personas="${PERSONA_TABLE_PATH:-config/agent_personas.csv}"
    local agents="${FLEET_AGENTS:-}" scope profile n entry agent missing=0 total=0
    if [ -n "$agents" ]; then
        scope="明確清單"
    else
        # 編號範圍也轉成同樣格式的清單，下面只有一條檢查路徑
        scope="第 $from 到 $to 號，人設 $profiles"
        for profile in $(echo "$profiles" | tr ',' ' '); do
            for n in $(seq "$from" "$to"); do
                agents="$agents${agents:+,}$(printf '%s-%02d' "$profile" "$n"):$profile"
            done
        done
    fi
    # 只取帳戶編號，不碰密碼；前後加換行，才能用 case 比對整行
    local nl='
'
    local ids="$nl$(echo "$AGENT_ACCOUNTS" | tr ',' '\n' | cut -d: -f1)$nl"
    for entry in $(echo "$agents" | tr ',' ' '); do
        agent="${entry%%:*}" profile="${entry#*:}"
        total=$((total + 1))
        case "$profile" in
            neutral|demographic|retail) ;;
            *) echo "未知的人設：$entry"; missing=$((missing + 1)) ;;
        esac
        case "$ids" in
            *"$nl$agent$nl"*) ;;
            *) echo "缺帳戶：.env 的 AGENT_ACCOUNTS 裡沒有 $agent"; missing=$((missing + 1)) ;;
        esac
        if [ -n "${CAPITAL_TABLE_PATH:-}" ] && ! grep -q "^$agent," "$CAPITAL_TABLE_PATH"; then
            echo "缺期初資金：$CAPITAL_TABLE_PATH 裡沒有 $agent"; missing=$((missing + 1))
        fi
        if [ "$profile" = demographic ] && ! grep -q "^$agent," "$personas"; then
            echo "缺人設：$personas 裡沒有 $agent"; missing=$((missing + 1))
        fi
    done
    echo "檢查了 $(agent_list_summary "$agents")，範圍：$scope，缺 $missing 項。"
    [ "$missing" -eq 0 ] || exit 1
    local per_agent="${MAX_TOTAL_COST_USD:-1.00}"
    echo "若每個 agent 都花到自己的上限，合計是 $(python -c "print(round($total * $per_agent, 2))") 美元；整批上限會先擋下來。"
}

# 正式實驗。設定（模型、推理強度、要跑哪些 agent、兩種花費上限）全部讀 config/experiments.yaml 的 planned_runs，
# 一律使用配對的期初資金表。要跑的 agent 是 planned_run.py 印出的 PLANNED_AGENT_LIST：
# 三組配對（第 1 到 triples 號）加兩組配對（第 triples+1 到 pairs_to 號，只有 neutral 與 demographic）。
# smoke 只跑第 1 號的三個人設各 5 天；之後的 run 會從這 5 天接著跑，不會重複花錢。
# rehearse 用 DRY_RUN 跑整份清單 3 天，檢查整批能不能順利跑完，不呼叫 API。
official() {
    local name="$1" action="$2" jobs="$3" settings line
    [ -n "$name" ] && [ -n "$action" ] \
        || { echo "用法：./scripts/mac.sh official <planned_runs 裡的名字> preflight|smoke|rehearse|run [同時幾個]"; exit 1; }
    case "$action" in
        preflight|smoke|rehearse|run) ;;
        *) echo "official 的動作只能是 preflight、smoke、rehearse 或 run：$action"; exit 1 ;;
    esac
    settings=$(python -m sinopac.experiment.planned_run "$name") || exit 1
    for line in $settings; do
        export "$line"
    done
    export CAPITAL_TABLE_PATH="${CAPITAL_TABLE_PATH:-config/agent_capital.csv}"
    echo "planned_runs.$name：三組配對第 1 到 $PLANNED_TRIPLES 號，兩組配對到第 $PLANNED_PAIRS_TO 號，$(agent_list_summary "$PLANNED_AGENT_LIST")"
    case "$action" in
        preflight) FLEET_AGENTS="$PLANNED_AGENT_LIST" preflight ;;
        smoke)     unset FLEET_AGENTS; fleet real 5 3 1 1 "neutral,demographic,retail" ;;
        rehearse)  FLEET_AGENTS="$PLANNED_AGENT_LIST" fleet dry 3 "$jobs" ;;
        run)       FLEET_AGENTS="$PLANNED_AGENT_LIST" fleet real 242 "$jobs" ;;
    esac
}

show() {
    local mode="$1" agent="$2"
    local dir state log a q="'"
    dir="$(state_dir "$mode")"
    state="$dir/backtest_state.sqlite"
    log="$dir/experiment_log.sqlite"
    [ -f "$state" ] && [ -f "$log" ] || { echo "$dir 裡沒有回測紀錄，請先跑 ./scripts/mac.sh $mode"; exit 1; }
    a="${agent//$q/$q$q}"   # SQL 字串裡的單引號要寫兩次
    echo "=== $mode / $agent：system prompt（人設段落加共用說明） ==="
    # 舊的狀態庫沒有這張表，查不到就略過
    sqlite3 -readonly "$state" \
        "SELECT 'profile=' || prompt_profile || '  hash=' || system_prompt_hash || char(10) || system_prompt
         FROM backtest_system_prompt_log WHERE agent_id = '$a' ORDER BY first_seen_at DESC LIMIT 1;" 2>/dev/null || true
    echo
    echo "=== $mode / $agent：最新一天的快照 ==="
    sqlite3 -readonly "$state" \
        "SELECT 'trade_date=' || trade_date || '  profile=' || prompt_profile || char(10) || snapshot_text
         FROM backtest_prompt_log WHERE agent_id = '$a' ORDER BY trade_date DESC LIMIT 1;"
    echo
    echo "=== $mode / $agent：每天的決策 ==="
    sqlite3 -readonly -header -separator ' | ' "$log" \
        "SELECT date, status, COALESCE(parsed_response, '') AS parsed_response
         FROM experiment_log WHERE agent_id = '$a' ORDER BY date, id;"
}

case "${1:-}" in
    build) build ;;
    test)
        build
        ctest --test-dir build --output-on-failure || true
        python -m pytest python/tests -q
        ;;
    etl)
        for s in validate_reference validate_prices validate_events; do
            python -m "sinopac.etl.$s"
        done
        # 先寫到暫存檔再整個換上去，避免正在讀取的程式讀到建到一半的資料庫。
        # data/raw/market-data 裡有 warmup_*.parquet 時會一併載入暖身期（由 sinopac.etl.build_warmup_prices 產生，需要外接硬碟上的原始檔）。
        python -m sinopac.etl.load_market_sqlite --out data/market.sqlite.new
        python -m sinopac.etl.load_corporate_actions --db data/market.sqlite.new
        mv data/market.sqlite.new data/market.sqlite
        # 驗證腳本會把本機路徑寫進有版控的品質報告，還原成 repo 內的版本
        git checkout -- data/metadata
        ;;
    dry)   run dry   "${2:-10}"  "${3:-agent1}" "${4:-neutral}" ;;
    codex) run codex "${2:-20}"  "${3:-agent1}" "${4:-neutral}" ;;
    real)  run real  "${2:-242}" "${3:-agent1}" "${4:-neutral}" ;;
    fleet) fleet "${2:-codex}" "${3:-20}" "${4:-3}" "${5:-1}" "${6:-1}" "${7:-neutral,demographic,retail}" ;;
    preflight) preflight "${2:-1}" "${3:-1}" "${4:-neutral,demographic,retail}" ;;
    official) official "${2:-}" "${3:-}" "${4:-3}" ;;
    show)  show "${2:-dry}" "${3:-agent1}" ;;
    reset)
        case "${2:-}" in
            "") rm -f data/bank.sqlite data/backtest_state.sqlite
                echo "已清除真實回測的帳本與進度（experiment_log.sqlite 保留）" ;;
            codex) rm -rf data/codex; echo "已刪除 data/codex（Codex 試跑的帳本、進度與決策紀錄）" ;;
            *) echo "reset 只接受 codex 或不加參數"; exit 1 ;;
        esac
        ;;
    *) awk 'NR > 1 && /^set /{exit} NR > 1' "$0" ;;
esac
