cmake_minimum_required(VERSION 3.20)
project(ai_trading_lab C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wconversion -Wsign-conversion")

find_package(SQLite3 REQUIRED)
find_package(CURL REQUIRED)

find_path(CJSON_INCLUDE_DIR cjson/cJSON.h)
find_library(CJSON_LIBRARY cjson)
if(NOT CJSON_INCLUDE_DIR OR NOT CJSON_LIBRARY)
    message(FATAL_ERROR "cJSON not found. Install libcjson-dev (apt) or equivalent.")
endif()

enable_testing()

# 倉庫根目錄：sql/、prompts/、config/ 放在 c/ 的上一層
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# Banking core (Phase 3) build.
#
# This target depends only on SQLite3 (no CURL, no cJSON) so it can be
# built and tested independently of the OpenAI client module, which is the
# only part of this repo that actually needs CURL/cJSON. find_package
# (SQLite3) is still required here -- if libsqlite3-dev isn't installed,
# configure will fail at the root CMakeLists.txt before this file is even
# reached, since the root file calls find_package(SQLite3 REQUIRED) first.


add_library(bankcore STATIC
    src/money.c
    src/config.c
    src/auth.c
    src/account.c
    src/portfolio.c
    src/market.c
    src/order.c
    src/ledger.c
    src/broker.c
    src/corporate_actions.c
    src/dbutil.c
)

target_include_directories(bankcore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(bankcore PUBLIC SQLite::SQLite3)

# Lets apps/tests locate sql/banking_schema.sql without hardcoding a path.
target_compile_definitions(bankcore PUBLIC
    BANKING_SCHEMA_SQL_PATH="${REPO_ROOT}/sql/banking_schema.sql"
)

# bank_server: the Phase 5 HTTP server binary (see apps/bank_server.c).
# Declared here (before bankhttp exists yet, further down this file) so its
# add_executable() call stays next to bankcore's definition; the actual
# target_link_libraries(bank_server PRIVATE bankhttp) call is below, once
# bankhttp (which bank_server actually needs for http_server.c/bank_api.c)
# has been defined.
add_executable(bank_server apps/bank_server.c)

# OpenAI client / agent runner (Phase 4). Only openai_client.c actually
# needs CURL+cJSON; experiment_log.c needs SQLite3. Kept as a separate
# target from bankcore since the two modules were built independently.
add_library(agentclient STATIC
    src/openai_client.c
    src/anthropic_messages.c
    src/codex_backend.c
    src/agent_runner.c
    src/persona.c
    src/agent_capital.c
    src/budget.c
    src/decision_validate.c
    src/experiment_log.c
    src/hashutil.c
    src/pending_order.c
)

target_include_directories(agentclient PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CJSON_INCLUDE_DIR}
)

target_link_libraries(agentclient PUBLIC
    SQLite::SQLite3
    CURL::libcurl
    ${CJSON_LIBRARY}
    m
)

target_compile_definitions(agentclient PUBLIC
    EXPERIMENT_LOG_SCHEMA_SQL_PATH="${REPO_ROOT}/sql/experiment_log_schema.sql"
)

add_executable(agent_worker apps/agent_worker.c)
target_link_libraries(agent_worker PRIVATE agentclient)

# Phase 5: HTTP layer (generic server plumbing + bank-specific handlers) and
# the backtest-day/checkpoint core. Kept as its own static library, built on
# top of both bankcore and agentclient, so bankcore/agentclient themselves
# stay untouched as independent, separately-testable targets.
find_package(Threads REQUIRED)

add_library(bankhttp STATIC
    src/http_server.c
    src/bank_api.c
    src/backtest_runner.c
    src/snapshot_builder.c
)

target_include_directories(bankhttp PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CJSON_INCLUDE_DIR}
)

target_link_libraries(bankhttp PUBLIC
    bankcore
    agentclient
    CURL::libcurl
    ${CJSON_LIBRARY}
    Threads::Threads
)

# bank_server is now the real HTTP server (see apps/bank_server.c), not the
# old non-networked demo driver.
target_link_libraries(bank_server PRIVATE bankhttp)

add_executable(backtest_runner apps/backtest_runner.c)
target_link_libraries(backtest_runner PRIVATE bankhttp)

# fleet_runner: process supervisor that runs many backtest_runner children
# in parallel with a bounded number alive at once. libc plus SQLite, which
# it uses only to read the experiment log for --max-fleet-cost-usd.
add_executable(fleet_runner apps/fleet_runner.c)
target_link_libraries(fleet_runner PRIVATE SQLite::SQLite3)

enable_testing()
add_subdirectory(tests)
