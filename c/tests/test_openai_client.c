/*
 * test_openai_client.c
 *
 * Exercises openai_client.{h,c}. This file requires libcurl and cJSON
 * development headers to compile (openai_client.h/.c depend on them), so
 * on a machine missing libcurl-dev/libcjson-dev it cannot be built -- see
 * the project README / task notes for how this was verified in an
 * environment without sudo access to install those packages (dev headers
 * were extracted from the .deb packages into a scratch directory purely
 * for local verification; this test file itself has no knowledge of that
 * and just expects curl/cjson headers to be on the include path, exactly
 * as a normal CMake configure would provide once the -dev packages are
 * actually installed on the machine).
 *
 * Covers (per project spec):
 *   - DRY_RUN returns a fixed, cleanly-parsable HOLD decision with zero
 *     tokens/cost and status DRY_RUN, with no network call made.
 *   - The budget gate (MAX_REQUESTS=0) blocks a non-DRY_RUN send before
 *     any network activity, returning OPENAI_STATUS_BUDGET_EXCEEDED, and
 *     leaves budget_state untouched (no request/cost recorded for a call
 *     that was never sent).
 *   - A non-DRY_RUN send with no API key returns
 *     OPENAI_STATUS_MISSING_API_KEY rather than attempting a network call.
 *   - decision_json_text / decision struct from a DRY_RUN response
 *     satisfies decision_validate_result() (it is a genuinely valid
 *     decision, not merely present).
 *   - Retry and backoff: openai_retry_delay_ms() growth, cap, jitter
 *     bounds, server hint honoured and capped; Retry-After /
 *     retry-after-ms parsing, nonsense ignored. Then the real retry loop
 *     of openai_client_send() against a fake HTTP server on 127.0.0.1
 *     (a forked child of this test; nothing leaves the machine), with
 *     the sleep replaced by a recorder so no test ever sleeps: server
 *     hints followed, backoff without hints, max_retries respected, the
 *     per-call total wait limit, insufficient_quota and 400 not retried,
 *     connection errors retried, one stderr line per wait without the
 *     API key, and a failed call never turned into a decision.
 *   - The cost on a successful response (logged as total_cost) and the
 *     budget's running total use the token prices in the budget config.
 *   - The Claude path (model ids starting with "claude-") against the
 *     same fake server: x-api-key and anthropic-version on the wire and no
 *     Bearer header, the request body Claude expects, usage and cost,
 *     refusal and max_tokens kept as failures (never a HOLD), rate limits
 *     and 529 overloads retried, the spend-limit 429 not retried, a
 *     missing ANTHROPIC_API_KEY caught before the network, and the
 *     provider, key, URL and ANTHROPIC_MAX_TOKENS read from the
 *     environment by model name.
 */
/* fork, sockets, dup/dup2 and setenv are POSIX, not strict C17. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include <arpa/inet.h>
#include <assert.h>
#include <cjson/cJSON.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "anthropic_messages.h"
#include "budget.h"
#include "decision_validate.h"
#include "openai_client.h"

static openai_client_config_t make_dry_run_config(void) {
    openai_client_config_t cfg;
    cfg.api_key = NULL;
    cfg.base_url = NULL; /* unused in DRY_RUN */
    cfg.model_id = NULL;
    cfg.reasoning_effort = NULL;
    cfg.structured_outputs = 1;
    cfg.request_timeout_seconds = 5;
    cfg.max_retries = 0;
    cfg.dry_run = 1;
    cfg.use_codex_backend = 0; /* these tests cover the API path only */
    cfg.codex_model = NULL;
    cfg.use_anthropic = 0; /* the OpenAI path; the Claude tests set this to 1 */
    cfg.max_output_tokens = 0;
    return cfg;
}

static openai_request_t make_minimal_request(void) {
    openai_request_t req;
    req.system_prompt = "system prompt text";
    req.user_prompt = "user prompt text";
    req.prompt_version = "test-v1";
    req.input_snapshot_hash = "deadbeefdeadbeef";
    req.schema_json = "{\"type\":\"object\"}";
    req.schema_name = "trading_decision";
    return req;
}

static void test_dry_run_returns_valid_hold(void) {
    openai_client_config_t cfg = make_dry_run_config();
    openai_request_t req = make_minimal_request();
    budget_config_t bcfg = {.max_total_cost_usd = 1.0,
                              .max_requests = 10,
                              .max_concurrent_requests = 1,
                              .stop_on_budget_exceeded = 1};
    budget_state_t bstate;
    budget_state_init(&bstate);

    openai_response_t resp = openai_client_send(&cfg, &req, &bcfg, &bstate);

    assert(resp.status == OPENAI_STATUS_DRY_RUN);
    assert(resp.decision_parsed == 1);
    assert(resp.input_tokens == 0);
    assert(resp.output_tokens == 0);
    assert(resp.cost_usd == 0.0);
    assert(resp.retry_count == 0);
    assert(resp.decision_json_text != NULL);
    assert(resp.raw_response_json != NULL);

    /* The DRY_RUN decision must be a genuinely valid HOLD, not just present. */
    assert(resp.decision.order_count == 0);
    size_t bad_index = 999;
    assert(decision_validate_result(&resp.decision, &bad_index) == DECISION_VALID_OK);
    assert(resp.decision.hold_reason != NULL && strlen(resp.decision.hold_reason) > 0);

    /* DRY_RUN must never touch the budget -- no real spend happened. */
    assert(bstate.request_count == 0);
    assert(bstate.total_cost_usd == 0.0);

    openai_response_free(&resp);
}

static void test_budget_exceeded_blocks_before_network(void) {
    openai_client_config_t cfg = make_dry_run_config();
    cfg.dry_run = 0; /* would be a real call if not blocked */
    cfg.api_key = "placeholder-not-a-real-key"; /* present, so MISSING_API_KEY wouldn't trigger first */

    openai_request_t req = make_minimal_request();
    budget_config_t bcfg = {.max_total_cost_usd = 1000.0,
                              .max_requests = 0, /* already at the limit: 0 allowed */
                              .max_concurrent_requests = 5,
                              .stop_on_budget_exceeded = 1};
    budget_state_t bstate;
    budget_state_init(&bstate);

    openai_response_t resp = openai_client_send(&cfg, &req, &bcfg, &bstate);

    assert(resp.status == OPENAI_STATUS_BUDGET_EXCEEDED);
    assert(resp.decision_parsed == 0); /* a blocked call must not fabricate a decision */
    assert(resp.input_tokens == 0 && resp.output_tokens == 0 && resp.cost_usd == 0.0);
    assert(bstate.request_count == 0); /* nothing was actually sent/charged */

    openai_response_free(&resp);
}

static void test_missing_api_key_blocks_before_network(void) {
    openai_client_config_t cfg = make_dry_run_config();
    cfg.dry_run = 0;
    cfg.api_key = NULL; /* explicitly absent */

    openai_request_t req = make_minimal_request();
    budget_config_t bcfg = {.max_total_cost_usd = 1000.0,
                              .max_requests = 10,
                              .max_concurrent_requests = 5,
                              .stop_on_budget_exceeded = 1};
    budget_state_t bstate;
    budget_state_init(&bstate);

    openai_response_t resp = openai_client_send(&cfg, &req, &bcfg, &bstate);

    assert(resp.status == OPENAI_STATUS_MISSING_API_KEY);
    assert(resp.decision_parsed == 0);
    assert(bstate.request_count == 0);

    openai_response_free(&resp);
}

static void test_status_to_string_disambiguates_failure_from_hold(void) {
    /* Sanity check that every failure status has a distinct, non-"OK",
     * non-"DRY_RUN" string -- this is the textual contract agent_runner
     * and the experiment log rely on to never confuse "API call failed"
     * with "model chose HOLD". */
    assert(strcmp(openai_status_to_string(OPENAI_STATUS_OK), "OK") == 0);
    assert(strcmp(openai_status_to_string(OPENAI_STATUS_DRY_RUN), "DRY_RUN") == 0);
    assert(strcmp(openai_status_to_string(OPENAI_STATUS_API_ERROR), "API_ERROR") == 0);
    assert(strcmp(openai_status_to_string(OPENAI_STATUS_API_ERROR), "OK") != 0);
    assert(strcmp(openai_status_to_string(OPENAI_STATUS_BUDGET_EXCEEDED), "DRY_RUN") != 0);
}

/* Research-validity guard: the agent must decide from its two text
 * messages alone. The request therefore has exactly these top-level
 * fields and no way to call a tool or search the web. If someone adds
 * "tools" (or any other field) to the request, this test fails and the
 * change has to be made deliberately, here, as well. */
static void test_request_body_is_two_text_messages_and_no_tools(void) {
    openai_client_config_t cfg = make_dry_run_config();
    cfg.model_id = "gpt-6.1-terra";
    cfg.reasoning_effort = "low";
    openai_request_t req = make_minimal_request();

    char *body = openai_client_build_request_body(&cfg, &req);
    assert(body != NULL);
    cJSON *root = cJSON_Parse(body);
    assert(cJSON_IsObject(root));

    static const char *const ALLOWED[] = {"model", "input", "reasoning", "text"};
    int seen = 0;
    cJSON *field = NULL;
    cJSON_ArrayForEach(field, root) {
        int allowed = 0;
        for (size_t i = 0; i < sizeof(ALLOWED) / sizeof(ALLOWED[0]); i++) {
            if (strcmp(field->string, ALLOWED[i]) == 0) allowed = 1;
        }
        if (!allowed) fprintf(stderr, "unexpected request field: %s\n", field->string);
        assert(allowed);
        seen++;
    }
    assert(seen == 4);
    assert(cJSON_GetObjectItemCaseSensitive(root, "tools") == NULL);
    assert(cJSON_GetObjectItemCaseSensitive(root, "tool_choice") == NULL);

    cJSON *input = cJSON_GetObjectItemCaseSensitive(root, "input");
    assert(cJSON_IsArray(input) && cJSON_GetArraySize(input) == 2);
    static const char *const ROLES[] = {"system", "user"};
    static const char *const TEXTS[] = {"system prompt text", "user prompt text"};
    for (int i = 0; i < 2; i++) {
        cJSON *msg = cJSON_GetArrayItem(input, i);
        cJSON *role = cJSON_GetObjectItemCaseSensitive(msg, "role");
        assert(cJSON_IsString(role) && strcmp(role->valuestring, ROLES[i]) == 0);
        cJSON *content = cJSON_GetObjectItemCaseSensitive(msg, "content");
        assert(cJSON_IsArray(content) && cJSON_GetArraySize(content) == 1);
        cJSON *part = cJSON_GetArrayItem(content, 0);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(part, "type");
        cJSON *text = cJSON_GetObjectItemCaseSensitive(part, "text");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "input_text") == 0);
        assert(cJSON_IsString(text) && strcmp(text->valuestring, TEXTS[i]) == 0);
    }

    /* The only output channel is the structured decision. */
    cJSON *format = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "text"), "format");
    cJSON *format_type = cJSON_GetObjectItemCaseSensitive(format, "type");
    assert(cJSON_IsString(format_type) && strcmp(format_type->valuestring, "json_schema") == 0);

    cJSON_Delete(root);
    free(body);
    printf("  ok   request body: two text messages, no tools\n");
}

/* ---- retry delay (pure) -------------------------------------------------------- */

static long nominal_ms(int attempt) {
    long d = 1000;
    for (int i = 1; i < attempt && d < 60000; i++) d *= 2;
    return d > 60000 ? 60000 : d;
}

static void test_retry_delay_growth_cap_and_jitter(void) {
    /* Lowest jitter: half the nominal delay, doubling from 1 s, capped at 60 s. */
    static const long at_zero[] = {500, 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000};
    for (int a = 1; a <= 9; a++) {
        assert(openai_retry_delay_ms(a, -1, 0.0) == at_zero[a - 1]);
    }
    /* Every jitter value stays in [d/2, d), and the cap holds far out. */
    for (int a = 1; a <= 40; a++) {
        long d = nominal_ms(a);
        for (int j = 0; j < 100; j++) {
            long w = openai_retry_delay_ms(a, -1, (double)j / 100.0);
            assert(w >= d / 2 && w < d);
        }
        assert(openai_retry_delay_ms(a, -1, 0.999999) < d);
        assert(openai_retry_delay_ms(a, -1, 0.999999) >= d - 1);
    }
    assert(openai_retry_delay_ms(1000000, -1, 0.5) == 45000);
    /* Out-of-range input is clamped, never trusted. */
    assert(openai_retry_delay_ms(0, -1, 0.0) == 500);
    assert(openai_retry_delay_ms(-3, -1, 0.0) == 500);
    assert(openai_retry_delay_ms(1, -1, -1.0) == 500);
    assert(openai_retry_delay_ms(1, -1, 7.0) < 1000);
    long w_nan = openai_retry_delay_ms(1, -1, (double)NAN);
    assert(w_nan >= 500 && w_nan < 1000);
    /* A server instruction wins over backoff, whatever the attempt or jitter, capped at 120 s. */
    assert(openai_retry_delay_ms(1, 0, 0.9) == 0);
    assert(openai_retry_delay_ms(1, 7000, 0.9) == 7000);
    assert(openai_retry_delay_ms(9, 1500, 0.0) == 1500);
    assert(openai_retry_delay_ms(1, 120000, 0.5) == 120000);
    assert(openai_retry_delay_ms(1, 500000, 0.5) == 120000);
    assert(openai_retry_delay_ms(1, 1000000000L, 0.5) == OPENAI_RETRY_SERVER_HINT_CAP_MS);
    printf("  ok   retry delay: growth, cap, jitter bounds, server hint\n");
}

static void test_retry_after_parsing(void) {
    /* Retry-After, delta-seconds. */
    assert(openai_parse_retry_after("30", 0) == 30000);
    assert(openai_parse_retry_after(" 2 ", 0) == 2000);
    assert(openai_parse_retry_after("1.5", 0) == 1500);
    assert(openai_parse_retry_after("0", 0) == 0);
    assert(openai_parse_retry_after("99999999999999", 0) == 1000000000L); /* clamped, then capped by the delay */
    /* Retry-After, HTTP-date: 2015-10-21T07:28:00Z is 1445412480. */
    assert(openai_parse_retry_after("Wed, 21 Oct 2015 07:28:30 GMT", 1445412480LL) == 30000);
    assert(openai_parse_retry_after("Wed, 21 Oct 2015 07:28:00 GMT", 1445412480LL) == 0);
    assert(openai_parse_retry_after("Wed, 21 Oct 2015 07:00:00 GMT", 1445412480LL) == 0); /* past */
    /* Nonsense is ignored. */
    static const char *const bad[] = {"", "   ", "abc", "-5", "+5", "1e3", "0x10", "12abc", "1.2.3",
                                      "inf", "nan", "NaN", "Infinity", "5 s", "Wed, 99 Foo 2015"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (openai_parse_retry_after(bad[i], 1445412480LL) != -1) fprintf(stderr, "accepted '%s'\n", bad[i]);
        assert(openai_parse_retry_after(bad[i], 1445412480LL) == -1);
    }
    assert(openai_parse_retry_after(NULL, 0) == -1);

    /* retry-after-ms. */
    assert(openai_parse_retry_after_ms("1500") == 1500);
    assert(openai_parse_retry_after_ms("20.2") == 21);
    assert(openai_parse_retry_after_ms("0") == 0);
    static const char *const bad_ms[] = {"", "-1", "abc", "1e5", "0x1f", "12ms", "nan"};
    for (size_t i = 0; i < sizeof(bad_ms) / sizeof(bad_ms[0]); i++) {
        assert(openai_parse_retry_after_ms(bad_ms[i]) == -1);
    }
    assert(openai_parse_retry_after_ms(NULL) == -1);
    printf("  ok   Retry-After / retry-after-ms parsing\n");
}

/* ---- the retry loop against a fake HTTP server ----------------------------------- */

#define MAX_SLEEPS 32
static long g_sleeps[MAX_SLEEPS];
static int g_n_sleeps = 0;

static void record_sleep(long ms) {
    assert(g_n_sleeps < MAX_SLEEPS);
    g_sleeps[g_n_sleeps++] = ms;
}

typedef struct {
    int status;
    const char *extra_headers; /* each line ending in \r\n, or "" */
    const char *body;
} fake_reply_t;

static const char k_ok_body[] =
    "{\"id\":\"resp_test\",\"status\":\"completed\",\"usage\":{\"input_tokens\":10,\"output_tokens\":5},"
    "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\","
    "\"text\":\"{\\\"orders\\\":[],\\\"hold_reason\\\":\\\"flat market\\\"}\"}]}]}";
static const char k_rate_body[] = "{\"error\":{\"message\":\"Rate limit reached\",\"type\":\"requests\","
                                  "\"code\":\"rate_limit_exceeded\"}}";
static const char k_quota_body[] = "{\"error\":{\"message\":\"You exceeded your current quota\","
                                   "\"type\":\"insufficient_quota\",\"code\":\"insufficient_quota\"}}";
static const char k_test_key[] = "sk-test-KEY-MUST-NOT-BE-PRINTED";

/* When set before start_fake_server, the server appends every request it
 * reads (headers and body) to this file, so a test can check what went
 * over the wire. */
static const char *g_capture_path = NULL;

static void capture(const char *data, size_t n) {
    if (g_capture_path == NULL) return;
    FILE *f = fopen(g_capture_path, "ab");
    if (f == NULL) return;
    fwrite(data, 1, n, f);
    fclose(f);
}

/* Reads one HTTP request (headers plus Content-Length body). */
static void read_request(int fd) {
    char buf[65536];
    size_t len = 0;
    char *end = NULL;
    while (end == NULL) {
        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n <= 0) return;
        len += (size_t)n;
        buf[len] = '\0';
        end = strstr(buf, "\r\n\r\n");
    }
    capture(buf, len);
    size_t content_length = 0;
    const char *cl = strstr(buf, "Content-Length:");
    if (cl == NULL) cl = strstr(buf, "content-length:");
    if (cl != NULL) content_length = (size_t)strtoul(cl + 15, NULL, 10);
    size_t have = len - (size_t)(end + 4 - buf);
    while (have < content_length) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) return;
        capture(buf, (size_t)n);
        have += (size_t)n;
    }
}

/* Starts a server on 127.0.0.1 that answers the given replies, one per
 * connection, then exits with the number of requests it served. */
static pid_t start_fake_server(const fake_reply_t *replies, int n, int *port_out) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(lfd >= 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(lfd, 8) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);
    *port_out = ntohs(addr.sin_port);

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        signal(SIGPIPE, SIG_IGN);
        alarm(10); /* never outlive a broken test */
        int served = 0;
        for (int i = 0; i < n; i++) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd < 0) break;
            read_request(cfd);
            char head[512];
            int hl = snprintf(head, sizeof(head),
                              "HTTP/1.1 %d Test\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                              "Connection: close\r\n%s\r\n",
                              replies[i].status, strlen(replies[i].body), replies[i].extra_headers);
            ssize_t w1 = write(cfd, head, (size_t)hl);
            ssize_t w2 = write(cfd, replies[i].body, strlen(replies[i].body));
            (void)w1;
            (void)w2;
            close(cfd);
            served++;
        }
        close(lfd);
        _exit(served);
    }
    close(lfd);
    return pid;
}

static int wait_server(pid_t pid) {
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

typedef struct {
    openai_response_t resp;
    budget_state_t bstate;
    char *stderr_text;
} live_result_t;

/* A unique empty file in TMPDIR; the caller unlinks it. */
static void make_temp_path(char *out, size_t out_size, const char *stem) {
    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir == NULL || tmpdir[0] == '\0') tmpdir = "/tmp";
    size_t tl = strlen(tmpdir);
    while (tl > 1 && tmpdir[tl - 1] == '/') tl--;
    snprintf(out, out_size, "%.*s/%s_XXXXXX", (int)tl, tmpdir, stem);
    int fd = mkstemp(out);
    assert(fd >= 0);
    close(fd);
}

/* One send with the given config, with the sleeps recorded instead of
 * slept and stderr captured. bcfg_in NULL means a roomy budget at zero
 * token prices. */
static live_result_t send_cfg(const openai_client_config_t *cfg, const openai_request_t *req,
                              const budget_config_t *bcfg_in) {
    budget_config_t bcfg = {.max_total_cost_usd = 1000.0,
                             .max_requests = 100,
                             .max_concurrent_requests = 5,
                             .stop_on_budget_exceeded = 1};
    if (bcfg_in != NULL) bcfg = *bcfg_in;
    live_result_t r;
    budget_state_init(&r.bstate);

    char err_buf[600];
    make_temp_path(err_buf, sizeof(err_buf), "test_openai_client_stderr");
    int efd = open(err_buf, O_WRONLY);
    assert(efd >= 0);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0);
    dup2(efd, STDERR_FILENO);

    g_n_sleeps = 0;
    openai_client_set_sleep_fn(record_sleep);
    r.resp = openai_client_send(cfg, req, &bcfg, &r.bstate);
    openai_client_set_sleep_fn(NULL);

    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    close(efd);
    r.stderr_text = openai_read_text_file(err_buf);
    assert(r.stderr_text != NULL);
    unlink(err_buf);
    return r;
}

/* One non-DRY_RUN send to http://127.0.0.1:<port>/v1/responses. */
static live_result_t send_to_port_with(int port, int max_retries, const budget_config_t *bcfg_in) {
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/responses", port);
    openai_client_config_t cfg = make_dry_run_config();
    cfg.dry_run = 0;
    cfg.api_key = (char *)k_test_key;
    cfg.base_url = url;
    cfg.model_id = "test-model";
    cfg.reasoning_effort = "low";
    cfg.request_timeout_seconds = 5;
    cfg.max_retries = max_retries;
    openai_request_t req = make_minimal_request();
    return send_cfg(&cfg, &req, bcfg_in);
}

static live_result_t send_to_port(int port, int max_retries) { return send_to_port_with(port, max_retries, NULL); }

static void live_free(live_result_t *r) {
    openai_response_free(&r->resp);
    free(r->stderr_text);
}

static int count_substr(const char *hay, const char *needle) {
    int n = 0;
    for (const char *p = strstr(hay, needle); p != NULL; p = strstr(p + 1, needle)) n++;
    return n;
}

static void test_retry_follows_server_hints_then_succeeds(void) {
    const fake_reply_t replies[] = {
        {429, "Retry-After: 7\r\n", k_rate_body},
        {503, "retry-after-ms: 1500\r\nRetry-After: 9\r\n", "{}"},
        {200, "", k_ok_body},
    };
    int port = 0;
    pid_t srv = start_fake_server(replies, 3, &port);
    live_result_t r = send_to_port(port, 6);
    assert(wait_server(srv) == 3);

    assert(r.resp.status == OPENAI_STATUS_OK && r.resp.decision_parsed == 1);
    assert(r.resp.retry_count == 2);
    assert(g_n_sleeps == 2 && g_sleeps[0] == 7000 && g_sleeps[1] == 1500); /* ms wins over Retry-After */
    assert(r.bstate.request_count == 1);
    assert(count_substr(r.stderr_text, "[openai_client]") == 2);
    assert(strstr(r.stderr_text, "HTTP 429 on attempt 1 of 7; waiting 7.0 s before retry 1 of 6 "
                                 "(server Retry-After)") != NULL);
    assert(strstr(r.stderr_text, "HTTP 503 on attempt 2 of 7; waiting 1.5 s before retry 2 of 6 "
                                 "(server retry-after-ms)") != NULL);
    assert(strstr(r.stderr_text, "KEY-MUST-NOT") == NULL);
    live_free(&r);
    printf("  ok   retry loop: server hints followed, then success\n");
}

/* The cost on the response (what agent_runner writes to the experiment
 * log's total_cost) and the budget's running total both follow the token
 * prices in the budget config, here gpt-6-luna's (0.10 / 0.50 per 1M). */
static void test_logged_cost_follows_configured_rates(void) {
    static const char big_usage_body[] =
        "{\"id\":\"resp_test\",\"status\":\"completed\",\"usage\":{\"input_tokens\":2000000,"
        "\"output_tokens\":1000000},"
        "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\","
        "\"text\":\"{\\\"orders\\\":[],\\\"hold_reason\\\":\\\"flat market\\\"}\"}]}]}";
    const fake_reply_t replies[] = {{200, "", big_usage_body}};
    setenv("INPUT_USD_PER_MILLION_TOKENS", "0.10", 1);
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "0.50", 1);
    budget_config_t bcfg = budget_config_from_env();
    unsetenv("INPUT_USD_PER_MILLION_TOKENS");
    unsetenv("OUTPUT_USD_PER_MILLION_TOKENS");
    assert(bcfg.bad_rate_variable == NULL);
    bcfg.max_total_cost_usd = 1000.0;
    bcfg.max_requests = 100;

    int port = 0;
    pid_t srv = start_fake_server(replies, 1, &port);
    live_result_t r = send_to_port_with(port, 0, &bcfg);
    assert(wait_server(srv) == 1);
    assert(r.resp.status == OPENAI_STATUS_OK);
    assert(r.resp.input_tokens == 2000000 && r.resp.output_tokens == 1000000);
    /* 2 x 0.10 + 1 x 0.50 = 0.70; the default prices would give 7.00. */
    assert(fabs(r.resp.cost_usd - 0.70) < 1e-9);
    assert(fabs(r.bstate.total_cost_usd - 0.70) < 1e-9);
    live_free(&r);
    printf("  ok   logged cost and budget total follow the configured token prices\n");
}

static void test_retry_backoff_until_max_retries(void) {
    const fake_reply_t replies[] = {
        {500, "", "{}"}, {502, "Retry-After: soon\r\n", "{}"}, {500, "", "{}"}, {500, "", "{}"},
    };
    int port = 0;
    pid_t srv = start_fake_server(replies, 4, &port);
    live_result_t r = send_to_port(port, 3);
    assert(wait_server(srv) == 4); /* 1 attempt + exactly 3 retries */

    assert(r.resp.status == OPENAI_STATUS_API_ERROR);
    assert(r.resp.decision_parsed == 0 && r.resp.decision.order_count == 0); /* never a HOLD */
    assert(r.resp.retry_count == 3);
    assert(g_n_sleeps == 3);
    for (int i = 0; i < 3; i++) {
        long d = nominal_ms(i + 1);
        assert(g_sleeps[i] >= d / 2 && g_sleeps[i] < d); /* nonsense "soon" ignored */
    }
    assert(r.bstate.request_count == 0 && r.bstate.total_cost_usd == 0.0);
    assert(count_substr(r.stderr_text, "(backoff)") == 3);
    assert(strstr(r.stderr_text, "KEY-MUST-NOT") == NULL);
    live_free(&r);
    printf("  ok   retry loop: backoff without hints, max_retries respected, failure stays a failure\n");
}

static void test_retry_total_wait_is_bounded(void) {
    fake_reply_t replies[8];
    for (int i = 0; i < 8; i++) {
        replies[i] = (fake_reply_t){429, "Retry-After: 120\r\n", k_rate_body};
    }
    int port = 0;
    pid_t srv = start_fake_server(replies, 4, &port);
    live_result_t r = send_to_port(port, OPENAI_MAX_RETRIES_LIMIT);
    assert(wait_server(srv) == 4);

    assert(r.resp.status == OPENAI_STATUS_API_ERROR && r.resp.decision_parsed == 0);
    assert(g_n_sleeps == 3 && g_sleeps[0] == 120000 && g_sleeps[1] == 120000 && g_sleeps[2] == 60000);
    assert(g_sleeps[0] + g_sleeps[1] + g_sleeps[2] == OPENAI_RETRY_MAX_TOTAL_WAIT_MS);
    assert(r.resp.retry_count == 3);
    assert(strstr(r.stderr_text, "shortened to the per-call wait limit") != NULL);
    assert(strstr(r.stderr_text, "giving up") != NULL);
    live_free(&r);
    printf("  ok   retry loop: total wait per call bounded at %ld s\n", OPENAI_RETRY_MAX_TOTAL_WAIT_MS / 1000L);
}

static void test_no_retry_for_quota_and_client_errors(void) {
    {
        const fake_reply_t replies[] = {{429, "Retry-After: 1\r\n", k_quota_body}};
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_to_port(port, 6);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_API_ERROR && r.resp.decision_parsed == 0);
        assert(r.resp.retry_count == 0 && g_n_sleeps == 0);
        assert(strstr(r.resp.error_message, "insufficient_quota") != NULL);
        live_free(&r);
    }
    {
        const fake_reply_t replies[] = {{400, "", "{\"error\":{\"message\":\"bad\"}}"}};
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_to_port(port, 6);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_API_ERROR && r.resp.retry_count == 0 && g_n_sleeps == 0);
        assert(r.stderr_text[0] == '\0');
        live_free(&r);
    }
    printf("  ok   retry loop: insufficient_quota and 400 are not retried\n");
}

static void test_connection_error_is_retried(void) {
    /* A port that was just free and is now closed: connection refused. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);
    int port = ntohs(addr.sin_port);
    close(fd);

    live_result_t r = send_to_port(port, 2);
    assert(r.resp.status == OPENAI_STATUS_API_ERROR && r.resp.decision_parsed == 0);
    assert(r.resp.retry_count == 2 && g_n_sleeps == 2);
    assert(g_sleeps[0] >= 500 && g_sleeps[0] < 1000 && g_sleeps[1] >= 1000 && g_sleeps[1] < 2000);
    assert(count_substr(r.stderr_text, "connection error") == 2);
    assert(strstr(r.stderr_text, "KEY-MUST-NOT") == NULL);
    live_free(&r);
    printf("  ok   retry loop: connection errors retried with backoff\n");
}

static void test_max_retries_from_env(void) {
    unsetenv("OPENAI_MAX_RETRIES");
    openai_client_config_t cfg = openai_client_config_from_env();
    assert(cfg.max_retries == OPENAI_DEFAULT_MAX_RETRIES && OPENAI_DEFAULT_MAX_RETRIES == 6);
    openai_client_config_free(&cfg);
    setenv("OPENAI_MAX_RETRIES", "2", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.max_retries == 2);
    openai_client_config_free(&cfg);
    setenv("OPENAI_MAX_RETRIES", "0", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.max_retries == 0);
    openai_client_config_free(&cfg);
    setenv("OPENAI_MAX_RETRIES", "999", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.max_retries == OPENAI_MAX_RETRIES_LIMIT);
    openai_client_config_free(&cfg);
    setenv("OPENAI_MAX_RETRIES", "many", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.max_retries == OPENAI_DEFAULT_MAX_RETRIES);
    openai_client_config_free(&cfg);
    unsetenv("OPENAI_MAX_RETRIES");
    printf("  ok   OPENAI_MAX_RETRIES\n");
}

/* ---- the Claude path ------------------------------------------------------------- */

/* A schema with a keyword Claude rejects, to see it removed on the wire. */
static const char k_claude_schema[] =
    "{\"type\":\"object\",\"properties\":{\"hold_reason\":{\"type\":\"string\",\"maxLength\":250}},"
    "\"required\":[\"hold_reason\"]}";
static const char k_claude_ok_body[] =
    "{\"id\":\"msg_test\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-haiku-5-5\","
    "\"content\":[{\"type\":\"thinking\",\"thinking\":\"weighing it\",\"signature\":\"sig\"},"
    "{\"type\":\"text\",\"text\":\"{\\\"orders\\\":[],\\\"hold_reason\\\":\\\"flat market\\\"}\"}],"
    "\"stop_reason\":\"end_turn\",\"stop_details\":null,"
    "\"usage\":{\"input_tokens\":1500000,\"cache_creation_input_tokens\":0,\"cache_read_input_tokens\":500000,"
    "\"output_tokens\":1000000}}";
static const char k_claude_rate_body[] =
    "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"Number of request tokens "
    "has exceeded your per-minute rate limit\"}}";
static const char k_claude_overloaded_body[] =
    "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}";
static const char k_claude_spend_body[] =
    "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"You have reached your "
    "specified API usage limits.\",\"details\":{\"error_code\":\"enforced_spend_limit_reached\"}}}";

/* One non-DRY_RUN Claude send to http://127.0.0.1:<port>/v1/messages. */
static live_result_t send_claude_to_port(int port, int max_retries, const budget_config_t *bcfg_in) {
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/messages", port);
    openai_client_config_t cfg = make_dry_run_config();
    cfg.dry_run = 0;
    cfg.api_key = (char *)k_test_key;
    cfg.base_url = url;
    cfg.model_id = "claude-haiku-5-5";
    cfg.reasoning_effort = "high";
    cfg.max_retries = max_retries;
    cfg.use_anthropic = 1;
    cfg.max_output_tokens = ANTHROPIC_DEFAULT_MAX_TOKENS;
    openai_request_t req = make_minimal_request();
    req.schema_json = (char *)k_claude_schema;
    return send_cfg(&cfg, &req, bcfg_in);
}

static void test_claude_success_headers_and_cost(void) {
    char capture_path[600];
    make_temp_path(capture_path, sizeof(capture_path), "test_openai_client_request");
    g_capture_path = capture_path; /* the forked server inherits it */

    setenv("INPUT_USD_PER_MILLION_TOKENS", "0.10", 1); /* claude-haiku-5-5 in config/models.yaml */
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "0.50", 1);
    budget_config_t bcfg = budget_config_from_env();
    unsetenv("INPUT_USD_PER_MILLION_TOKENS");
    unsetenv("OUTPUT_USD_PER_MILLION_TOKENS");
    assert(bcfg.bad_rate_variable == NULL);
    bcfg.max_total_cost_usd = 1000.0;
    bcfg.max_requests = 100;

    const fake_reply_t replies[] = {{200, "", k_claude_ok_body}};
    int port = 0;
    pid_t srv = start_fake_server(replies, 1, &port);
    g_capture_path = NULL;
    live_result_t r = send_claude_to_port(port, 0, &bcfg);
    assert(wait_server(srv) == 1);

    assert(r.resp.status == OPENAI_STATUS_OK && r.resp.decision_parsed == 1);
    assert(r.resp.decision.order_count == 0);
    assert(strcmp(r.resp.request_id, "msg_test") == 0);
    /* Cache reads count as input at the full price (no caching is used, so
     * this only ever overstates the cost). 2 x 0.10 + 1 x 0.50 = 0.70. */
    assert(r.resp.input_tokens == 2000000 && r.resp.output_tokens == 1000000);
    assert(fabs(r.resp.cost_usd - 0.70) < 1e-9 && fabs(r.bstate.total_cost_usd - 0.70) < 1e-9);
    assert(r.bstate.request_count == 1);
    assert(strstr(r.stderr_text, "KEY-MUST-NOT") == NULL);

    char *wire = openai_read_text_file(capture_path);
    assert(wire != NULL);
    unlink(capture_path);
    assert(strncmp(wire, "POST /v1/messages ", strlen("POST /v1/messages ")) == 0);
    assert(strstr(wire, "\r\nx-api-key: sk-test-KEY-MUST-NOT-BE-PRINTED\r\n") != NULL);
    assert(strstr(wire, "\r\nanthropic-version: " ANTHROPIC_API_VERSION "\r\n") != NULL);
    assert(strstr(wire, "Bearer") == NULL && strstr(wire, "Authorization") == NULL);
    assert(strstr(wire, "\"model\":\"claude-haiku-5-5\"") != NULL);
    assert(strstr(wire, "\"max_tokens\":16000") != NULL);
    assert(strstr(wire, "\"output_config\":{\"effort\":\"high\",\"format\":{\"type\":\"json_schema\"") != NULL);
    assert(strstr(wire, "maxLength") == NULL);
    assert(strstr(wire, "\"tools\"") == NULL && strstr(wire, "\"thinking\"") == NULL &&
           strstr(wire, "\"temperature\"") == NULL && strstr(wire, "\"reasoning\"") == NULL);
    free(wire);
    live_free(&r);
    printf("  ok   Claude: x-api-key and anthropic-version sent, no Bearer; usage and cost logged\n");
}

static void test_claude_refusal_and_truncation_are_failures(void) {
    {
        const fake_reply_t replies[] = {
            {200, "",
             "{\"id\":\"msg_r\",\"type\":\"message\",\"content\":[],\"stop_reason\":\"refusal\","
             "\"stop_details\":{\"type\":\"refusal\",\"category\":null,\"explanation\":\"declined\"},"
             "\"usage\":{\"input_tokens\":4000,\"output_tokens\":3}}"},
        };
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_claude_to_port(port, 6, NULL);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_REFUSAL);
        assert(r.resp.decision_parsed == 0 && r.resp.decision.order_count == 0); /* never a HOLD */
        assert(r.resp.retry_count == 0 && g_n_sleeps == 0);
        assert(r.resp.input_tokens == 4000 && r.bstate.request_count == 1); /* billed, so counted */
        assert(strstr(r.resp.error_message, "declined") != NULL);
        live_free(&r);
    }
    {
        const fake_reply_t replies[] = {
            {200, "",
             "{\"id\":\"msg_t\",\"type\":\"message\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"...\","
             "\"signature\":\"s\"}],\"stop_reason\":\"max_tokens\","
             "\"usage\":{\"input_tokens\":4000,\"output_tokens\":16000}}"},
        };
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_claude_to_port(port, 6, NULL);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_TRUNCATED);
        assert(r.resp.decision_parsed == 0 && r.resp.decision.order_count == 0); /* never a HOLD */
        assert(r.resp.retry_count == 0);
        assert(r.resp.output_tokens == 16000 && r.bstate.request_count == 1);
        assert(strstr(r.resp.error_message, "ANTHROPIC_MAX_TOKENS") != NULL);
        live_free(&r);
    }
    printf("  ok   Claude: refusal and max_tokens are failures, billed, never a HOLD\n");
}

static void test_claude_retries(void) {
    {
        const fake_reply_t replies[] = {
            {429, "retry-after: 3\r\n", k_claude_rate_body},
            {529, "", k_claude_overloaded_body},
            {200, "", k_claude_ok_body},
        };
        int port = 0;
        pid_t srv = start_fake_server(replies, 3, &port);
        live_result_t r = send_claude_to_port(port, 6, NULL);
        assert(wait_server(srv) == 3);
        assert(r.resp.status == OPENAI_STATUS_OK && r.resp.decision_parsed == 1);
        assert(r.resp.retry_count == 2 && g_n_sleeps == 2);
        assert(g_sleeps[0] == 3000); /* lower-case retry-after followed */
        assert(g_sleeps[1] >= nominal_ms(2) / 2 && g_sleeps[1] < nominal_ms(2));
        assert(strstr(r.stderr_text, "HTTP 529 on attempt 2 of 7") != NULL);
        assert(strstr(r.stderr_text, "KEY-MUST-NOT") == NULL);
        live_free(&r);
    }
    {
        const fake_reply_t replies[] = {{429, "retry-after: 1\r\n", k_claude_spend_body}};
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_claude_to_port(port, 6, NULL);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_API_ERROR && r.resp.decision_parsed == 0);
        assert(r.resp.retry_count == 0 && g_n_sleeps == 0);
        assert(strstr(r.resp.error_message, "enforced_spend_limit_reached") != NULL);
        assert(r.bstate.request_count == 0);
        live_free(&r);
    }
    {
        /* A reply in the OpenAI shape is not a Claude message. */
        const fake_reply_t replies[] = {{200, "", k_ok_body}};
        int port = 0;
        pid_t srv = start_fake_server(replies, 1, &port);
        live_result_t r = send_claude_to_port(port, 0, NULL);
        assert(wait_server(srv) == 1);
        assert(r.resp.status == OPENAI_STATUS_JSON_PARSE_ERROR && r.resp.decision_parsed == 0);
        assert(strstr(r.resp.error_message, "Anthropic Messages API shape") != NULL);
        live_free(&r);
    }
    printf("  ok   Claude: rate limits and 529 retried; spend limit not retried; wrong shape rejected\n");
}

static void test_claude_missing_key_blocks_before_network(void) {
    openai_client_config_t cfg = make_dry_run_config();
    cfg.dry_run = 0;
    cfg.api_key = NULL;
    cfg.base_url = "http://127.0.0.1:9/v1/messages";
    cfg.model_id = "claude-haiku-5-5";
    cfg.reasoning_effort = "high";
    cfg.use_anthropic = 1;
    openai_request_t req = make_minimal_request();
    budget_config_t bcfg = {.max_total_cost_usd = 1000.0,
                            .max_requests = 10,
                            .max_concurrent_requests = 5,
                            .stop_on_budget_exceeded = 1};
    budget_state_t bstate;
    budget_state_init(&bstate);
    openai_response_t resp = openai_client_send(&cfg, &req, &bcfg, &bstate);
    assert(resp.status == OPENAI_STATUS_MISSING_API_KEY && resp.decision_parsed == 0);
    assert(strstr(resp.error_message, "ANTHROPIC_API_KEY") != NULL);
    assert(bstate.request_count == 0);
    openai_response_free(&resp);
    printf("  ok   Claude: a missing ANTHROPIC_API_KEY stops the call before the network\n");
}

/* The model name picks the provider, and each provider reads only its own
 * key and URL. */
static void test_claude_provider_from_env(void) {
    static const char *const vars[] = {"OPENAI_MODEL",       "OPENAI_API_KEY",       "OPENAI_BASE_URL",
                                       "ANTHROPIC_API_KEY",  "ANTHROPIC_BASE_URL",   "ANTHROPIC_MAX_TOKENS",
                                       "LLM_BACKEND"};
    enum { N_VARS = sizeof(vars) / sizeof(vars[0]) };
    char *saved[N_VARS];
    for (int i = 0; i < N_VARS; i++) {
        const char *v = getenv(vars[i]);
        saved[i] = v != NULL ? strdup(v) : NULL;
        unsetenv(vars[i]);
    }

    /* A Claude model never picks up the OpenAI key or URL. */
    setenv("OPENAI_MODEL", "claude-haiku-5-5", 1);
    setenv("OPENAI_API_KEY", "sk-openai-only", 1);
    setenv("OPENAI_BASE_URL", "http://openai.invalid/v1/responses", 1);
    openai_client_config_t cfg = openai_client_config_from_env();
    assert(cfg.use_anthropic == 1 && cfg.api_key == NULL);
    assert(strcmp(cfg.base_url, ANTHROPIC_DEFAULT_BASE_URL) == 0);
    assert(cfg.max_output_tokens == ANTHROPIC_DEFAULT_MAX_TOKENS);
    openai_client_config_free(&cfg);

    setenv("ANTHROPIC_API_KEY", "sk-ant-test", 1);
    setenv("ANTHROPIC_BASE_URL", "http://127.0.0.1:1/v1/messages", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.use_anthropic == 1 && strcmp(cfg.api_key, "sk-ant-test") == 0);
    assert(strcmp(cfg.base_url, "http://127.0.0.1:1/v1/messages") == 0);
    openai_client_config_free(&cfg);

    /* An OpenAI model never picks up the Anthropic key or URL. */
    setenv("OPENAI_MODEL", "gpt-6-luna", 1);
    unsetenv("OPENAI_API_KEY");
    cfg = openai_client_config_from_env();
    assert(cfg.use_anthropic == 0 && cfg.api_key == NULL);
    assert(strcmp(cfg.base_url, "http://openai.invalid/v1/responses") == 0);
    openai_client_config_free(&cfg);

    /* The Codex CLI trial runs never call Claude. */
    setenv("OPENAI_MODEL", "claude-haiku-5-5", 1);
    setenv("LLM_BACKEND", "codex", 1);
    cfg = openai_client_config_from_env();
    assert(cfg.use_anthropic == 0);
    openai_client_config_free(&cfg);
    unsetenv("LLM_BACKEND");

    /* ANTHROPIC_MAX_TOKENS: used inside 1..128000, else the default. */
    static const struct {
        const char *value;
        int expected;
    } cases[] = {{"32000", 32000}, {"128000", 128000}, {"0", 16000}, {"200000", 16000}, {"lots", 16000}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        setenv("ANTHROPIC_MAX_TOKENS", cases[i].value, 1);
        cfg = openai_client_config_from_env();
        assert(cfg.max_output_tokens == cases[i].expected);
        openai_client_config_free(&cfg);
    }

    for (int i = 0; i < N_VARS; i++) {
        if (saved[i] != NULL) {
            setenv(vars[i], saved[i], 1);
            free(saved[i]);
        } else {
            unsetenv(vars[i]);
        }
    }
    printf("  ok   Claude: provider, key, URL and ANTHROPIC_MAX_TOKENS follow the model name\n");
}

int main(void) {
    /* The fake server is on 127.0.0.1; a proxy from the environment must
     * not intercept it. */
    static const char *const proxies[] = {"http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
                                          "all_proxy",  "ALL_PROXY"};
    for (size_t i = 0; i < sizeof(proxies) / sizeof(proxies[0]); i++) unsetenv(proxies[i]);

    test_dry_run_returns_valid_hold();
    test_budget_exceeded_blocks_before_network();
    test_missing_api_key_blocks_before_network();
    test_status_to_string_disambiguates_failure_from_hold();
    test_request_body_is_two_text_messages_and_no_tools();
    test_retry_delay_growth_cap_and_jitter();
    test_retry_after_parsing();
    test_max_retries_from_env();
    test_retry_follows_server_hints_then_succeeds();
    test_logged_cost_follows_configured_rates();
    test_retry_backoff_until_max_retries();
    test_retry_total_wait_is_bounded();
    test_no_retry_for_quota_and_client_errors();
    test_connection_error_is_retried();
    test_claude_success_headers_and_cost();
    test_claude_refusal_and_truncation_are_failures();
    test_claude_retries();
    test_claude_missing_key_blocks_before_network();
    test_claude_provider_from_env();
    printf("test_openai_client: ALL TESTS PASSED\n");
    return 0;
}
