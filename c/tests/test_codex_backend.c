/* setenv/mkdtemp/realpath are POSIX extensions, not part of strict C17 --
 * request them explicitly before any system header below. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE /* macOS: mkdtemp is only declared at the full Darwin level */

/*
 * test_codex_backend.c
 *
 * Exercises codex_backend_run() against a fake `codex` executable that
 * this test writes itself (a tiny /bin/sh script selected via CODEX_BIN),
 * so it needs no network and no Codex subscription. The fake dumps its
 * argv, stdin, the schema file and a listing of the -C directory into a
 * scratch directory, then behaves according to FAKE_MODE.
 *
 * TMPDIR is pointed at a private, initially empty directory, so after
 * every call the test can check that the backend removed its work
 * directory on that path.
 *
 * Covers:
 *   - success: decision text, thread id, token counts, attempted == 1,
 *     with Codex's non-fatal "error" warning item in the stream (the real
 *     CLI emits one on every run) not counted as tool use;
 *   - argument passing: the system prompt with quotes, a backslash, a tab
 *     and newlines reaches Codex as a correctly escaped TOML string, the
 *     user prompt arrives on stdin, the schema file is intact, the
 *     isolation flags are present;
 *   - the -C directory is empty, outside the repo, and is the child's cwd;
 *   - tool use in the event stream -> LOCAL_ERROR, no decision;
 *   - turn.failed -> API_ERROR; non-zero exit -> API_ERROR with stderr;
 *     clean exit without a final message -> API_ERROR;
 *   - timeout -> TIMEOUT (the only slow case, about 1 s);
 *   - executable not found -> LOCAL_ERROR, attempted == 0.
 */
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "codex_backend.h"

static char g_scratch[512];  /* fake's dump files live here */
static char g_tmproot[512];  /* TMPDIR seen by the backend */
static char g_fake[600];     /* path of the fake codex */

static const char k_decision[] = "{\"orders\":[],\"hold_reason\":\"flat market\"}";
static const char k_schema[] = "{\"type\":\"object\",\"properties\":{}}";

static const char k_fake_script[] =
    "#!/bin/sh\n"
    "out=''; cwd=''; schema=''; prev=''\n"
    "for a in \"$@\"; do\n"
    "  case \"$prev\" in\n"
    "    -o) out=\"$a\" ;;\n"
    "    -C) cwd=\"$a\" ;;\n"
    "    --output-schema) schema=\"$a\" ;;\n"
    "  esac\n"
    "  prev=\"$a\"\n"
    "done\n"
    "d=\"$FAKE_DIR\"\n"
    "printf '%s\\000' \"$@\" > \"$d/argv.bin\"\n"
    "cat > \"$d/stdin.txt\"\n"
    "cat \"$schema\" > \"$d/schema.txt\"\n"
    "printf '%s' \"$cwd\" > \"$d/cwd_path.txt\"\n"
    "ls -A \"$cwd\" > \"$d/cwd_listing.txt\"\n"
    "if [ \"$(pwd -P)\" = \"$(cd \"$cwd\" && pwd -P)\" ]; then echo same; else echo different; fi"
    " > \"$d/pwd_check.txt\"\n"
    "case \"$FAKE_MODE\" in\n"
    "  ok)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_123\"}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"w0\",\"type\":\"error\","
    "\"message\":\"Code Mode is unavailable because code-mode host is disabled.\"}}'\n"
    "    echo '{\"type\":\"turn.started\"}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i0\",\"type\":\"reasoning\",\"text\":\"hm\"}}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i1\",\"type\":\"agent_message\",\"text\":\"x\"}}'\n"
    "    echo '{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":1234,"
    "\"cached_input_tokens\":1000,\"output_tokens\":56}}'\n"
    "    printf '%s' '{\"orders\":[],\"hold_reason\":\"flat market\"}' > \"$out\"\n"
    "    echo 'Reading prompt from stdin...' >&2 ;;\n"
    "  tool)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_tool\"}'\n"
    "    echo '{\"type\":\"item.started\",\"item\":{\"id\":\"i0\",\"type\":\"command_execution\","
    "\"command\":\"cat prices.csv\"}}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i1\",\"type\":\"agent_message\",\"text\":\"x\"}}'\n"
    "    echo '{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}'\n"
    "    printf '%s' '{\"orders\":[],\"hold_reason\":\"peeked\"}' > \"$out\" ;;\n"
    "  reconnect)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_recon\"}'\n"
    "    echo '{\"type\":\"turn.started\"}'\n"
    "    echo '{\"type\":\"error\",\"message\":\"Reconnecting... 2/5 (unexpected status 403 Forbidden: "
    "Unknown error, url: wss://example.invalid/responses)\"}'\n"
    "    echo '{\"type\":\"error\",\"message\":\"Reconnecting... 5/5 (unexpected status 403 Forbidden)\"}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"w1\",\"type\":\"error\","
    "\"message\":\"Falling back from WebSockets to HTTPS transport.\"}}'\n"
    "    echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i1\",\"type\":\"agent_message\",\"text\":\"x\"}}'\n"
    "    echo '{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":900,\"output_tokens\":40}}'\n"
    "    printf '%s' '{\"orders\":[],\"hold_reason\":\"after reconnect\"}' > \"$out\" ;;\n"
    "  errornoturn)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_err\"}'\n"
    "    echo '{\"type\":\"error\",\"message\":\"stream disconnected before completion\"}'\n"
    "    printf '%s' '{\"orders\":[],\"hold_reason\":\"stale\"}' > \"$out\" ;;\n"
    "  turnfailed)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_fail\"}'\n"
    "    echo '{\"type\":\"turn.failed\",\"error\":{\"message\":\"usage limit reached\"}}'\n"
    "    exit 1 ;;\n"
    "  exit3)\n"
    "    echo 'boom: model not available' >&2\n"
    "    exit 3 ;;\n"
    "  nomessage)\n"
    "    echo '{\"type\":\"thread.started\",\"thread_id\":\"thr_empty\"}' ;;\n"
    "  sleep)\n"
    "    sleep 5 ;;\n"
    "esac\n"
    "exit 0\n";

/* ---- helpers ---------------------------------------------------------------- */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fputs(text, f);
    fclose(f);
}

static char *scratch_path(const char *name) {
    static char buf[700];
    snprintf(buf, sizeof(buf), "%s/%s", g_scratch, name);
    return buf;
}

static char *read_scratch(const char *name) { return openai_read_text_file(scratch_path(name)); }

/* Removes the fake's dump files so a later case cannot pass on stale data. */
static void clear_scratch(void) {
    static const char *const names[] = {"argv.bin",     "stdin.txt",       "schema.txt",
                                        "cwd_path.txt", "cwd_listing.txt", "pwd_check.txt"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        unlink(scratch_path(names[i]));
    }
}

/* The backend must remove its work directory on every path. */
static void assert_tmproot_empty(void) {
    DIR *d = opendir(g_tmproot);
    assert(d != NULL);
    struct dirent *e;
    int entries = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            fprintf(stderr, "leftover in TMPDIR: %s\n", e->d_name);
            entries++;
        }
    }
    closedir(d);
    assert(entries == 0);
}

static void free_result(codex_result_t *r) {
    free(r->decision_json_text);
    free(r->raw_events);
    free(r->thread_id);
    free(r->error_message);
    memset(r, 0, sizeof(*r));
}

static openai_client_config_t make_cfg(int timeout_s) {
    openai_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.model_id = "codex-cli:test-model";
    cfg.codex_model = "test-model";
    cfg.reasoning_effort = "low";
    cfg.request_timeout_seconds = timeout_s;
    cfg.use_codex_backend = 1;
    return cfg;
}

static openai_request_t make_req(const char *system_prompt) {
    openai_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = (char *)system_prompt;
    req.user_prompt = "DATE 2024-01-02\n2330 close 593.0\n";
    req.schema_json = (char *)k_schema;
    req.schema_name = "trading_decision";
    return req;
}

static codex_result_t run_mode(const char *mode, int timeout_s, const char *system_prompt) {
    clear_scratch();
    setenv("FAKE_MODE", mode, 1);
    openai_client_config_t cfg = make_cfg(timeout_s);
    openai_request_t req = make_req(system_prompt);
    codex_result_t r = codex_backend_run(&cfg, &req);
    assert_tmproot_empty();
    return r;
}

/* Splits the fake's NUL-separated argv dump. Returns the count. */
static size_t load_argv(char *buf, size_t len, const char **out, size_t max) {
    size_t n = 0;
    size_t start = 0;
    for (size_t i = 0; i < len && n < max; i++) {
        if (buf[i] == '\0') {
            out[n++] = buf + start;
            start = i + 1;
        }
    }
    return n;
}

static int argv_has_pair(const char **argv, size_t n, const char *flag, const char *value) {
    for (size_t i = 0; i + 1 < n; i++) {
        if (strcmp(argv[i], flag) == 0 && strcmp(argv[i + 1], value) == 0) {
            return 1;
        }
    }
    return 0;
}

static int argv_has(const char **argv, size_t n, const char *flag) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return 1;
        }
    }
    return 0;
}

/* ---- cases -------------------------------------------------------------------- */

static void test_success_and_arguments(void) {
    /* Quotes, a backslash, a tab, CRLF, newlines and non-ASCII text: all
     * must survive the TOML round trip. */
    const char *system_prompt = "You are \"neutral\".\nPath C:\\data\tX\r\n台股\n";
    codex_result_t r = run_mode("ok", 10, system_prompt);

    assert(r.status == OPENAI_STATUS_OK);
    assert(r.attempted == 1);
    assert(r.error_message == NULL);
    assert(r.decision_json_text != NULL && strcmp(r.decision_json_text, k_decision) == 0);
    assert(r.thread_id != NULL && strcmp(r.thread_id, "thr_123") == 0);
    assert(r.input_tokens == 1234);
    assert(r.output_tokens == 56);
    assert(r.raw_events != NULL && strstr(r.raw_events, "\"turn.completed\"") != NULL);

    /* argv: read the binary dump with its exact length. */
    FILE *f = fopen(scratch_path("argv.bin"), "rb");
    assert(f != NULL);
    static char buf[65536];
    size_t len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    const char *argv[128];
    size_t n = load_argv(buf, len, argv, 128);
    assert(n > 10);
    assert(strcmp(argv[0], "exec") == 0);
    assert(strcmp(argv[n - 1], "-") == 0);
    assert(argv_has_pair(argv, n, "-m", "test-model"));
    assert(argv_has_pair(argv, n, "-c", "model_reasoning_effort=\"low\""));
    assert(argv_has_pair(argv, n, "-c", "web_search=\"disabled\""));
    assert(argv_has_pair(argv, n, "-c",
                         "developer_instructions=\"You are \\\"neutral\\\".\\nPath C:\\\\data\\tX"
                         "\\r\\n台股\\n\\nDecide only from the information in this conversation. "
                         "Do not run commands, read files, browse, or call any tool.\""));
    assert(argv_has_pair(argv, n, "--sandbox", "read-only"));
    assert(argv_has_pair(argv, n, "--disable", "shell_tool"));
    assert(argv_has_pair(argv, n, "--disable", "unified_exec"));
    assert(argv_has_pair(argv, n, "--disable", "chronicle"));
    assert(argv_has_pair(argv, n, "--color", "never"));
    assert(argv_has(argv, n, "--ignore-user-config"));
    assert(argv_has(argv, n, "--ignore-rules"));
    assert(argv_has(argv, n, "--skip-git-repo-check"));
    assert(argv_has(argv, n, "--ephemeral"));
    assert(argv_has(argv, n, "--json"));
    assert(argv_has(argv, n, "--output-schema"));

    char *stdin_text = read_scratch("stdin.txt");
    assert(stdin_text != NULL && strcmp(stdin_text, "DATE 2024-01-02\n2330 close 593.0\n") == 0);
    free(stdin_text);

    char *schema = read_scratch("schema.txt");
    assert(schema != NULL && strcmp(schema, k_schema) == 0);
    free(schema);

    /* -C directory: empty, under our TMPDIR, outside the repo, and the
     * child's actual cwd. */
    char *listing = read_scratch("cwd_listing.txt");
    assert(listing != NULL && listing[0] == '\0');
    free(listing);
    char *cwd = read_scratch("cwd_path.txt");
    assert(cwd != NULL);
    assert(strncmp(cwd, g_tmproot, strlen(g_tmproot)) == 0);
    char repo[1024];
    snprintf(repo, sizeof(repo), "%s", __FILE__);
    char *slash = strrchr(repo, '/');
    assert(slash != NULL);
    *slash = '\0'; /* .../tests */
    slash = strrchr(repo, '/');
    if (slash != NULL) {
        *slash = '\0'; /* repo root */
    }
    if (repo[0] == '/') {
        assert(strncmp(cwd, repo, strlen(repo)) != 0);
    }
    free(cwd);
    char *pwd_check = read_scratch("pwd_check.txt");
    assert(pwd_check != NULL && strcmp(pwd_check, "same\n") == 0);
    free(pwd_check);

    free_result(&r);
    printf("  ok   success, argv escaping, stdin, schema, empty cwd\n");
}

static void test_empty_system_prompt(void) {
    codex_result_t r = run_mode("ok", 10, NULL);
    assert(r.status == OPENAI_STATUS_OK);
    FILE *f = fopen(scratch_path("argv.bin"), "rb");
    assert(f != NULL);
    static char buf[65536];
    size_t len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    const char *argv[128];
    size_t n = load_argv(buf, len, argv, 128);
    assert(argv_has_pair(argv, n, "-c",
                         "developer_instructions=\"Decide only from the information in this "
                         "conversation. Do not run commands, read files, browse, or call any "
                         "tool.\""));
    free_result(&r);
    printf("  ok   NULL system prompt\n");
}

static void test_tool_use(void) {
    codex_result_t r = run_mode("tool", 10, "sys");
    assert(r.status == OPENAI_STATUS_LOCAL_ERROR);
    assert(r.attempted == 1);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "command_execution") != NULL);
    assert(r.raw_events != NULL && strstr(r.raw_events, "command_execution") != NULL);
    assert(r.thread_id != NULL && strcmp(r.thread_id, "thr_tool") == 0);
    free_result(&r);
    printf("  ok   tool use -> LOCAL_ERROR, no decision\n");
}

/* Codex recovering by itself is not a failure. This is the exact stream a
 * real run produced when its WebSocket was refused: "error" notices while
 * reconnecting, a fallback to HTTPS, then a normal answer. */
static void test_reconnect_then_answer_is_ok(void) {
    codex_result_t r = run_mode("reconnect", 10, "sys");
    assert(r.status == OPENAI_STATUS_OK);
    assert(r.error_message == NULL);
    assert(r.decision_json_text != NULL && strstr(r.decision_json_text, "after reconnect") != NULL);
    assert(r.input_tokens == 900 && r.output_tokens == 40);
    assert(r.raw_events != NULL && strstr(r.raw_events, "Reconnecting") != NULL);
    free_result(&r);
    printf("  ok   reconnect notices + completed turn -> OK\n");
}

/* ...but an "error" with no completed turn is still a failure, even if a
 * final-message file is lying around and the process exits 0. */
static void test_error_without_completed_turn(void) {
    codex_result_t r = run_mode("errornoturn", 10, "sys");
    assert(r.status == OPENAI_STATUS_API_ERROR);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "stream disconnected") != NULL);
    free_result(&r);
    printf("  ok   error without completed turn -> API_ERROR, no decision\n");
}

static void test_turn_failed(void) {
    codex_result_t r = run_mode("turnfailed", 10, "sys");
    assert(r.status == OPENAI_STATUS_API_ERROR);
    assert(r.attempted == 1);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "usage limit reached") != NULL);
    free_result(&r);
    printf("  ok   turn.failed -> API_ERROR\n");
}

static void test_nonzero_exit(void) {
    codex_result_t r = run_mode("exit3", 10, "sys");
    assert(r.status == OPENAI_STATUS_API_ERROR);
    assert(r.attempted == 1);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "status 3") != NULL);
    assert(strstr(r.error_message, "boom: model not available") != NULL);
    assert(r.raw_events != NULL && r.raw_events[0] == '\0');
    free_result(&r);
    printf("  ok   non-zero exit -> API_ERROR with stderr tail\n");
}

static void test_no_final_message(void) {
    codex_result_t r = run_mode("nomessage", 10, "sys");
    assert(r.status == OPENAI_STATUS_API_ERROR);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "final message") != NULL);
    free_result(&r);
    printf("  ok   clean exit without final message -> API_ERROR\n");
}

static void test_timeout(void) {
    double t0 = now_s();
    codex_result_t r = run_mode("sleep", 1, "sys");
    double elapsed = now_s() - t0;
    assert(r.status == OPENAI_STATUS_TIMEOUT);
    assert(r.attempted == 1);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL);
    assert(elapsed >= 0.9 && elapsed < 3.0);
    free_result(&r);
    printf("  ok   timeout -> TIMEOUT (%.2fs)\n", elapsed);
}

static void test_missing_executable(void) {
    char missing[700];
    snprintf(missing, sizeof(missing), "%s/no-such-codex", g_scratch);
    setenv("CODEX_BIN", missing, 1);
    codex_result_t r = run_mode("ok", 10, "sys");
    setenv("CODEX_BIN", g_fake, 1);
    assert(r.status == OPENAI_STATUS_LOCAL_ERROR);
    assert(r.attempted == 0);
    assert(r.decision_json_text == NULL);
    assert(r.error_message != NULL && strstr(r.error_message, "could not execute") != NULL);
    free_result(&r);
    printf("  ok   missing executable -> LOCAL_ERROR, attempted 0\n");
}

int main(void) {
    double t0 = now_s();
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') {
        base = "/tmp";
    }
    snprintf(g_scratch, sizeof(g_scratch), "%s/test_codex_backend_XXXXXX", base);
    char *made = mkdtemp(g_scratch);
    assert(made != NULL);
    snprintf(g_tmproot, sizeof(g_tmproot), "%s/tmproot", g_scratch);
    int rc = mkdir(g_tmproot, 0700);
    assert(rc == 0);
    snprintf(g_fake, sizeof(g_fake), "%s/fake-codex", g_scratch);
    write_file(g_fake, k_fake_script);
    rc = chmod(g_fake, 0755);
    assert(rc == 0);
    (void)made;
    (void)rc;

    setenv("CODEX_BIN", g_fake, 1);
    setenv("FAKE_DIR", g_scratch, 1);
    setenv("TMPDIR", g_tmproot, 1);

    test_success_and_arguments();
    test_empty_system_prompt();
    test_tool_use();
    test_reconnect_then_answer_is_ok();
    test_error_without_completed_turn();
    test_turn_failed();
    test_nonzero_exit();
    test_no_final_message();
    test_missing_executable();
    test_timeout();

    clear_scratch();
    unlink(g_fake);
    rmdir(g_tmproot);
    rmdir(g_scratch);
    printf("test_codex_backend: all passed (%.2fs)\n", now_s() - t0);
    return 0;
}
