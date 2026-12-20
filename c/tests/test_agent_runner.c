/* setenv/unsetenv/mkstemp/strdup are POSIX/XSI extensions, not part of
 * strict C17 -- request them explicitly before any system header below
 * pulls in its declarations. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE

/*
 * test_agent_runner.c
 *
 * Exercises agent_runner.{h,c} end-to-end in DRY_RUN mode (no network, no
 * cost), using the real prompts/system.md, prompts/retail.md,
 * prompts/demographic.md and prompts/decision.schema.json files from the
 * repo (the demographic persona table is a temporary file). Like
 * test_openai_client.c, this requires libcurl + cJSON + SQLite dev
 * headers to compile because agent_runner.h pulls in openai_client.h and
 * experiment_log.h transitively.
 *
 * Covers (per project spec):
 *   - DRY_RUN end-to-end run produces a valid, executable-decision-free
 *     HOLD result (has_executable_decision == 0, hold_reason set,
 *     pending_orders empty) for both the "neutral" and "retail" prompt
 *     profiles -- i.e. both prompt files load and the pipeline completes --
 *     and for "demographic" with a temporary PERSONA_TABLE_PATH.
 *   - A demographic agent missing from the persona table is LOCAL_ERROR
 *     with zero executable orders, and error_message names the agent.
 *   - A local failure (missing prompts directory) is reported as
 *     LOCAL_ERROR and -- critically -- still produces zero executable
 *     orders, proving failures are never silently turned into HOLD orders
 *     that happen to look the same as a real HOLD decision.
 *   - The bank-submit callback is only invoked when
 *     has_executable_decision is 1; it must NOT fire for a HOLD result.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_runner.h"

static int g_submit_called = 0;

static void submit_cb(const pending_order_list_t *orders, void *user_data) {
    (void)orders;
    (void)user_data;
    g_submit_called = 1;
}

/* Locates the repo's prompts/ directory relative to the current working
 * directory, trying a few likely CTest working directories, and exports
 * PROMPTS_DIR so agent_runner_config_from_env() picks it up. Returns 1 on
 * success, 0 if it could not be found. */
static int setenv_prompts_dir(void) {
    static const char *const candidates[] = {"prompts", "../prompts", "../../prompts",
                                                "../../../prompts"};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        char probe[512];
        snprintf(probe, sizeof(probe), "%s/decision.schema.json", candidates[i]);
        if (access(probe, R_OK) == 0) {
            setenv("PROMPTS_DIR", candidates[i], 1);
            return 1;
        }
    }
#ifdef TEST_REPO_PROMPTS_DIR
    /* Build directory outside the repo: use the source-tree path that
     * tests/CMakeLists.txt compiles in. */
    if (access(TEST_REPO_PROMPTS_DIR "/decision.schema.json", R_OK) == 0) {
        setenv("PROMPTS_DIR", TEST_REPO_PROMPTS_DIR, 1);
        return 1;
    }
#endif
    return 0;
}

/* mkstemp under $TMPDIR (fallback /tmp) with the given prefix; writes
 * `content` if non-NULL. Returns the heap path. */
static char *make_temp_file(const char *prefix, const char *content) {
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') base = "/tmp";
    size_t len = strlen(base);
    while (len > 1 && base[len - 1] == '/') len--;
    size_t size = len + strlen(prefix) + 16;
    char *path = (char *)malloc(size);
    if (path == NULL) {
        return NULL;
    }
    snprintf(path, size, "%.*s/%sXXXXXX", (int)len, base, prefix);
    int fd = mkstemp(path);
    if (fd < 0) {
        free(path);
        return NULL;
    }
    if (content != NULL) {
        size_t n = strlen(content);
        ssize_t written = write(fd, content, n);
        assert(written == (ssize_t)n);
        (void)written;
    }
    close(fd);
    return path;
}

static char *make_temp_db_path(void) { return make_temp_file("experiment_log_test_", NULL); }

static void test_dry_run_neutral_is_valid_hold(void) {
    setenv("DRY_RUN", "true", 1);
    char *db_path = make_temp_db_path();
    assert(db_path != NULL);
    setenv("EXPERIMENT_LOG_DB_PATH", db_path, 1);

    agent_runner_config_t cfg = agent_runner_config_from_env("test-agent-neutral", "neutral");

    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-11-27", "TWSE 2330 closed flat. No news.");

    budget_state_t bstate;
    budget_state_init(&bstate);

    g_submit_called = 0;
    agent_run_result_t result =
        agent_runner_run_once(&cfg, &bstate, &snapshot, submit_cb, NULL);

    assert(result.status == OPENAI_STATUS_DRY_RUN);
    assert(result.has_executable_decision == 0);
    assert(result.pending_orders.count == 0);
    assert(result.hold_reason != NULL);
    assert(result.error_message == NULL); /* a successful HOLD is not an error */
    assert(g_submit_called == 0);           /* must not fire for a non-executable HOLD */

    assert(strcmp(result.log_record.status, "DRY_RUN") == 0);
    assert(strcmp(result.log_record.agent_id, "test-agent-neutral") == 0);
    assert(strcmp(result.log_record.prompt_version, "neutral-v6") == 0);
    assert(result.log_record.input_tokens == 0);
    assert(result.log_record.total_cost == 0.0);

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);
    remove(db_path);
    free(db_path);
}

static void test_dry_run_retail_profile_also_works(void) {
    setenv("DRY_RUN", "true", 1);
    char *db_path = make_temp_db_path();
    assert(db_path != NULL);
    setenv("EXPERIMENT_LOG_DB_PATH", db_path, 1);

    agent_runner_config_t cfg = agent_runner_config_from_env("test-agent-retail", "retail");

    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-11-27", "TWSE 2330 up 1.2%. No disclosed events.");

    budget_state_t bstate;
    budget_state_init(&bstate);

    agent_run_result_t result = agent_runner_run_once(&cfg, &bstate, &snapshot, NULL, NULL);

    assert(result.status == OPENAI_STATUS_DRY_RUN);
    assert(result.has_executable_decision == 0);
    assert(strcmp(result.log_record.prompt_version, "retail-v6") == 0);

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);
    remove(db_path);
    free(db_path);
}

static void test_local_error_never_becomes_executable(void) {
    setenv("DRY_RUN", "true", 1);
    /* Point at a directory that does not contain the prompt files, so
     * prompt/schema loading fails and we hit the LOCAL_ERROR path --
     * this must NOT be reported as a usable HOLD decision. */
    char *saved_prompts_dir_env = getenv("PROMPTS_DIR");
    char *saved_copy = saved_prompts_dir_env != NULL ? strdup(saved_prompts_dir_env) : NULL;
    setenv("PROMPTS_DIR", "/nonexistent-prompts-dir-for-testing", 1);

    char *db_path = make_temp_db_path();
    assert(db_path != NULL);
    setenv("EXPERIMENT_LOG_DB_PATH", db_path, 1);

    agent_runner_config_t cfg = agent_runner_config_from_env("test-agent-fail", "neutral");

    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-11-27", "irrelevant");

    budget_state_t bstate;
    budget_state_init(&bstate);

    g_submit_called = 0;
    agent_run_result_t result =
        agent_runner_run_once(&cfg, &bstate, &snapshot, submit_cb, NULL);

    assert(result.status == OPENAI_STATUS_LOCAL_ERROR);
    assert(result.has_executable_decision == 0);
    assert(result.pending_orders.count == 0);
    assert(result.error_message != NULL);
    assert(strstr(result.error_message, "system.md") != NULL); /* names the missing file */
    assert(g_submit_called == 0);
    assert(strcmp(result.log_record.status, "LOCAL_ERROR") == 0);

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);
    remove(db_path);
    free(db_path);

    if (saved_copy != NULL) {
        setenv("PROMPTS_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        unsetenv("PROMPTS_DIR");
    }
}

static const char *const PERSONA_TABLE_CSV =
    "agent_id,age,education,household_income,household_type\n"
    "demographic-01,37 years old,a bachelor's degree,\"between NT$1,000,000 and NT$1,499,999\","
    "a married couple with children\n";

static void test_dry_run_demographic_profile(void) {
    setenv("DRY_RUN", "true", 1);
    char *db_path = make_temp_db_path();
    char *table_path = make_temp_file("agent_personas_", PERSONA_TABLE_CSV);
    assert(db_path != NULL && table_path != NULL);
    setenv("EXPERIMENT_LOG_DB_PATH", db_path, 1);
    setenv("PERSONA_TABLE_PATH", table_path, 1);

    agent_runner_config_t cfg = agent_runner_config_from_env("demographic-01", "demographic");
    assert(strcmp(cfg.persona_table_path, table_path) == 0);

    /* The prompt this agent actually sends carries its background. */
    char *err = NULL;
    char *system_prompt = agent_runner_build_system_prompt(&cfg, &err);
    assert(system_prompt != NULL && err == NULL);
    assert(strstr(system_prompt, "37 years old") != NULL);
    assert(strstr(system_prompt, "between NT$1,000,000 and NT$1,499,999") != NULL);
    free(system_prompt);

    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-11-27", "TWSE 2330 up 1.2%. No disclosed events.");
    budget_state_t bstate;
    budget_state_init(&bstate);

    agent_run_result_t result = agent_runner_run_once(&cfg, &bstate, &snapshot, NULL, NULL);
    assert(result.status == OPENAI_STATUS_DRY_RUN);
    assert(result.has_executable_decision == 0);
    assert(result.error_message == NULL);
    assert(strcmp(result.log_record.prompt_version, "demographic-v6") == 0);

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);
    unsetenv("PERSONA_TABLE_PATH");
    remove(table_path);
    remove(db_path);
    free(table_path);
    free(db_path);
}

static void test_demographic_agent_missing_from_table(void) {
    setenv("DRY_RUN", "true", 1);
    char *db_path = make_temp_db_path();
    char *table_path = make_temp_file("agent_personas_", PERSONA_TABLE_CSV);
    assert(db_path != NULL && table_path != NULL);
    setenv("EXPERIMENT_LOG_DB_PATH", db_path, 1);
    setenv("PERSONA_TABLE_PATH", table_path, 1);

    agent_runner_config_t cfg = agent_runner_config_from_env("demographic-07", "demographic");
    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-11-27", "irrelevant");
    budget_state_t bstate;
    budget_state_init(&bstate);

    g_submit_called = 0;
    agent_run_result_t result = agent_runner_run_once(&cfg, &bstate, &snapshot, submit_cb, NULL);
    assert(result.status == OPENAI_STATUS_LOCAL_ERROR);
    assert(result.has_executable_decision == 0);
    assert(result.pending_orders.count == 0);
    assert(g_submit_called == 0);
    assert(result.error_message != NULL);
    /* The specific reason, not a generic "failed to load" sentence. */
    assert(strstr(result.error_message, "demographic-07") != NULL);
    assert(strstr(result.error_message, "not in the persona table") != NULL);
    assert(strcmp(result.log_record.status, "LOCAL_ERROR") == 0);
    assert(strcmp(result.log_record.prompt_version, "demographic-v6") == 0);

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);
    unsetenv("PERSONA_TABLE_PATH");
    remove(table_path);
    remove(db_path);
    free(table_path);
    free(db_path);
}

int main(void) {
    if (!setenv_prompts_dir()) {
        fprintf(stderr,
                 "test_agent_runner: could not locate prompts/decision.schema.json from cwd; "
                 "set PROMPTS_DIR or run ctest from a working directory under the repo root\n");
        return 1;
    }

    test_dry_run_neutral_is_valid_hold();
    test_dry_run_retail_profile_also_works();
    test_local_error_never_becomes_executable();
    test_dry_run_demographic_profile();
    test_demographic_agent_missing_from_table();

    printf("test_agent_runner: ALL TESTS PASSED\n");
    return 0;
}
