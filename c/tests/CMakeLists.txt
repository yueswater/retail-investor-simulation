# Unit tests for the banking core (CMakeLists.txt enables testing and
# add_subdirectory()s this). Each test is a small standalone executable
# with its own main() that exit()s non-zero on the first failed
# assertion (see test_helpers.h) -- no external test framework dependency.

set(BANK_CORE_TESTS
    test_money
    test_auth
    test_isolation
    test_trading_rules
    test_corporate_actions
)

foreach(test_name ${BANK_CORE_TESTS})
    add_executable(${test_name} ${test_name}.c)
    target_link_libraries(${test_name} PRIVATE bankcore)
    target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# Phase 4 (OpenAI client / agent runner) tests -- link agentclient instead.
set(AGENT_CLIENT_TESTS
    test_decision_validate
    test_budget
    test_pending_order
    test_openai_client
    test_anthropic_messages
    test_agent_runner
    test_codex_backend
    test_persona
)

foreach(test_name ${AGENT_CLIENT_TESTS})
    add_executable(${test_name} ${test_name}.c)
    target_link_libraries(${test_name} PRIVATE agentclient)
    target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # Fallback for tests that read the real prompts/ files when the build
    # directory is outside the repo, where the relative ../prompts probes
    # cannot reach it.
    target_compile_definitions(${test_name} PRIVATE
        TEST_REPO_PROMPTS_DIR="${REPO_ROOT}/prompts")
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# Phase 5 (HTTP server / bank API / backtest checkpoint-resume) tests --
# link bankhttp, which pulls in both bankcore and agentclient plus
# CURL/cJSON/Threads. test_agent_capital is here rather than with the
# agentclient tests because, besides src/agent_capital.c (agentclient), it
# covers the starting-capital record in src/backtest_runner.c (bankhttp).
set(BANK_HTTP_TESTS
    test_http_server
    test_bank_api
    test_checkpoint_resume
    test_snapshot_builder
    test_agent_capital
)

foreach(test_name ${BANK_HTTP_TESTS})
    add_executable(${test_name} ${test_name}.c)
    target_link_libraries(${test_name} PRIVATE bankhttp)
    target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# fleet_runner's test includes apps/fleet_runner.c directly (its main() is
# compiled out with FLEET_RUNNER_NO_MAIN), so it links no project library,
# only SQLite (the fleet spending ceiling reads the experiment log).
add_executable(test_fleet_runner test_fleet_runner.c)
target_link_libraries(test_fleet_runner PRIVATE SQLite::SQLite3)
target_include_directories(test_fleet_runner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_fleet_runner COMMAND test_fleet_runner)
