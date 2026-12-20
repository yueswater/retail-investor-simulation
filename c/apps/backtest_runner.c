/* _POSIX_C_SOURCE / _DEFAULT_SOURCE: setenv is a POSIX extension not
 * declared under strict -std=c17. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * backtest_runner: the Phase 5 daily decision-loop orchestrator (spec
 * section 5.1).
 *
 * Process boundary (spec section 0): this binary is a SEPARATE process
 * from bank_server and talks to it ONLY over the HTTP API in
 * include/bank_api.h, using libcurl -- exactly like a real agent would,
 * except this process also plays the role of "the exchange's clock" via
 * the admin-only POST /admin/settle extension (see bank_api.h) to drive
 * T+1 settlement, since nothing else in the system knows what simulated
 * "today" is.
 *
 * Per-day loop (see src/backtest_runner.c for the shared, testable
 * core):
 *   for each trading day T from the calendar (data/market.sqlite's
 *   trading_calendar table, loaded by python/etl/load_market_sqlite.py):
 *     1. skip T entirely if checkpointed done already (resume safety)
 *     2. POST /admin/settle for settlement_date=T (settles any order
 *        placed on T-1 targeting T's VWAP)
 *     3. build a point-in-time snapshot for T with src/snapshot_builder.c:
 *        index levels, a liquid-stock table with trailing returns, the
 *        agent's own account (fetched over HTTP from bank_server and valued
 *        at T's close), and its last few days of decisions and fills.
 *        Nothing dated after T is read; see snapshot_builder.h for the
 *        exact rule, including the stricter one for US indices.
 *     4. run agent_runner_run_once() (DRY_RUN unless explicitly overridden,
 *        see main()) and POST any resulting orders to /orders with
 *        trade_date=T, settlement_date=next trading day after T
 *     5. mark T done in the checkpoint table
 *   The loop stops at the first day that does not complete (step 3, 4 or
 *   5 failed): the end-of-run summary is still printed, valued as of the
 *   last completed day, and the process exits 3. A re-run resumes from
 *   that day. A run where every day completes or was checkpointed exits 0.
 *
 * DRY_RUN defaults to forced "true" at the top of main() regardless of
 * whatever the environment says, so that running this binary can never
 * accidentally spend real money. The ONLY way to make it issue real paid
 * API calls is to explicitly set BOTH DRY_RUN=false AND
 * ALLOW_REAL_API=true -- a single stray DRY_RUN=false left over in a
 * shell is not enough by itself.
 *
 * Starting capital: CAPITAL_TABLE_PATH unset or empty is the control
 * setting (AGENT_CAPITAL_DEFAULT_TWD, NT$10,000,000, for every agent).
 * Set, it names the per-agent CSV table (agent_id,initial_capital_twd)
 * that bank_server must have been started with too; see
 * include/agent_capital.h. This process resolves the same amount at
 * startup and uses it for the snapshot's "starting capital" and the
 * final return. It exits 1 before the first day if the amount cannot be
 * resolved, if it differs from the amount this (EXPERIMENT_ID, agent)
 * was first run with (table backtest_initial_capital in the state DB),
 * or if the bank account has no orders yet but a cash balance other than
 * that amount (a bank DB created under the other capital setting).
 */

#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "agent_capital.h"
#include "agent_runner.h"
#include "backtest_runner.h"
#include "money.h"
#include "snapshot_builder.h"

/* ---- tiny libcurl helpers (deliberately local to this app; mirrors the
 * pattern in src/openai_client.c's perform_once()/curl_write_cb()) ------ */

struct curl_buf {
    char *data;
    size_t len;
};

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    struct curl_buf *buf = (struct curl_buf *)userp;
    char *ptr = (char *)realloc(buf->data, buf->len + realsize + 1);
    if (!ptr) return 0;
    buf->data = ptr;
    memcpy(&buf->data[buf->len], contents, realsize);
    buf->len += realsize;
    buf->data[buf->len] = '\0';
    return realsize;
}

static CURLcode http_request(const char *method, const char *url, const char *auth_header,
                              const char *post_body, long *out_status, char **out_body) {
    CURL *curl = curl_easy_init();
    if (!curl) return CURLE_FAILED_INIT;

    struct curl_buf buf = {NULL, 0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (auth_header && auth_header[0] != '\0') headers = curl_slist_append(headers, auth_header);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body ? post_body : "");
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, out_status);
    } else {
        *out_status = 0;
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    *out_body = buf.data;
    return rc;
}

/* ---- settlement / order-submission transport (backtest_settle_fn_t /
 * backtest_submit_order_fn_t implementations backed by real HTTP calls) -- */

typedef struct {
    char base_url[256];
    char admin_token[128];
    /* The agent this runner drives. Every settle call is limited to this
     * account, so parallel runners never settle each other's orders. */
    char account_id[128];
} settle_ctx_t;

static int http_settle_fn(void *ctx_, const char *market, int64_t settlement_date) {
    settle_ctx_t *ctx = (settle_ctx_t *)ctx_;
    /* An empty account_id would make the server settle every account,
     * which is exactly the cross-runner race this field prevents. */
    if (ctx->account_id[0] == '\0') {
        fprintf(stderr, "[backtest_runner] settle refused: no account_id in the settle context\n");
        return -1;
    }
    char url[384];
    snprintf(url, sizeof(url), "%s/admin/settle", ctx->base_url);

    cJSON *body = cJSON_CreateObject();
    if (market) cJSON_AddStringToObject(body, "market", market);
    cJSON_AddStringToObject(body, "account_id", ctx->account_id);
    cJSON_AddNumberToObject(body, "settlement_date", (double)settlement_date);
    char *body_text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    char auth_header[256];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", ctx->admin_token);

    long status = 0;
    char *resp_body = NULL;
    CURLcode rc = http_request("POST", url, auth_header, body_text, &status, &resp_body);
    free(body_text);

    int ok = (rc == CURLE_OK && status >= 200 && status < 300);
    if (!ok) {
        fprintf(stderr, "[backtest_runner] settle failed (curl_rc=%d http_status=%ld): %s\n", rc, status,
                resp_body ? resp_body : "(no body)");
    }
    free(resp_body);
    return ok ? 0 : -1;
}

typedef struct {
    char base_url[256];
    char session_token[128];
} submit_ctx_t;

static int http_submit_order_fn(void *ctx_, const char *client_order_id, const char *ticker,
                                 const char *market, order_side_t side, int64_t shares, int64_t trade_date,
                                 int64_t settlement_date) {
    submit_ctx_t *ctx = (submit_ctx_t *)ctx_;
    char url[384];
    snprintf(url, sizeof(url), "%s/orders", ctx->base_url);

    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "client_order_id", client_order_id);
    cJSON_AddStringToObject(body, "ticker", ticker);
    cJSON_AddStringToObject(body, "market", market);
    cJSON_AddStringToObject(body, "side", side == ORDER_SIDE_BUY ? "BUY" : "SELL");
    cJSON_AddNumberToObject(body, "shares", (double)shares);
    cJSON_AddNumberToObject(body, "trade_date", (double)trade_date);
    cJSON_AddNumberToObject(body, "settlement_date", (double)settlement_date);
    char *body_text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    char auth_header[256];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", ctx->session_token);

    long status = 0;
    char *resp_body = NULL;
    CURLcode rc = http_request("POST", url, auth_header, body_text, &status, &resp_body);
    free(body_text);

    int ok = (rc == CURLE_OK && status >= 200 && status < 300);
    printf("[backtest_runner]   order %s %s x%lld -> http_status=%ld body=%s\n",
           side == ORDER_SIDE_BUY ? "BUY" : "SELL", ticker, (long long)shares, status,
           resp_body ? resp_body : "(no body)");
    free(resp_body);
    return ok ? 0 : -1;
}

/* ---- small helpers -------------------------------------------------------- */

static char *format_scaled(int64_t scaled, char *out, size_t out_size) {
    long long whole = scaled / MONEY_SCALE;
    long long frac = scaled % MONEY_SCALE;
    if (frac < 0) frac = -frac;
    snprintf(out, out_size, "%lld.%04lld", whole, frac);
    return out;
}

static int64_t yyyymmdd_to_next_calendar_day(int64_t yyyymmdd) {
    /* Fallback only, used when there is no further calendar row available
     * (i.e. trade_date is the last date in the loaded window). */
    return yyyymmdd + 1;
}

static int env_int_or(const char *name, int fallback) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') return fallback;
    int parsed = atoi(v);
    return parsed > 0 ? parsed : fallback;
}

/* GET <base_url><path> with the agent's session token. Returns the body
 * (caller frees) or NULL if the request did not return 200. */
static char *bank_get(const char *base_url, const char *path, const char *session_token) {
    char url[384], auth_header[256];
    snprintf(url, sizeof(url), "%s%s", base_url, path);
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session_token);
    long status = 0;
    char *body = NULL;
    http_request("GET", url, auth_header, NULL, &status, &body);
    if (status != 200) {
        free(body);
        return NULL;
    }
    return body;
}

/* Guard against a bank database created under a different capital
 * setting: bank_server never changes an existing account's balance, so
 * after switching CAPITAL_TABLE_PATH on or off without resetting the bank
 * DB, the agent would trade with one amount while this process reports
 * returns against another. Only an account with no orders at all can be
 * checked this way (any order may have moved cash); for one with orders
 * the state DB's record (backtest_capital_record_or_check) is the guard.
 * Returns 0 when the account is consistent or cannot be checked because
 * it has orders, -1 (message printed) otherwise. */
static int check_fresh_account_capital(const char *base_url, const char *session_token, const char *agent_id,
                                       int64_t expected_scaled, const char *setting_desc) {
    char *orders_body = bank_get(base_url, "/orders/me", session_token);
    cJSON *orders = orders_body ? cJSON_Parse(orders_body) : NULL;
    free(orders_body);
    if (!cJSON_IsArray(orders)) {
        fprintf(stderr, "[backtest_runner] cannot check the starting capital: GET /orders/me failed for '%s'\n",
                agent_id);
        cJSON_Delete(orders);
        return -1;
    }
    int order_count = cJSON_GetArraySize(orders);
    cJSON_Delete(orders);
    if (order_count > 0) return 0;

    char *acc_body = bank_get(base_url, "/account/me", session_token);
    cJSON *acc = acc_body ? cJSON_Parse(acc_body) : NULL;
    free(acc_body);
    cJSON *cash_j = acc ? cJSON_GetObjectItemCaseSensitive(acc, "cash_balance_scaled") : NULL;
    if (!cJSON_IsNumber(cash_j)) {
        fprintf(stderr, "[backtest_runner] cannot check the starting capital: GET /account/me failed for '%s'\n",
                agent_id);
        cJSON_Delete(acc);
        return -1;
    }
    /* Exact in a double for any balance below 2^53 scaled units (about
     * NT$900 billion), far above any capital this project uses. */
    int64_t cash = (int64_t)cash_j->valuedouble;
    cJSON_Delete(acc);
    if (cash == expected_scaled) return 0;

    char expected_buf[48], actual_buf[48];
    fprintf(stderr,
            "[backtest_runner] starting capital mismatch for agent '%s': this run expects NT$%s (%s), but the "
            "bank account has no orders yet and holds NT$%s. The bank database was created under a different "
            "capital setting and must be reset: stop bank_server, delete its BANK_DB_PATH file and this run's "
            "STATE_DB_PATH file, and start both again with the same CAPITAL_TABLE_PATH.\n",
            agent_id, agent_capital_format_twd(expected_scaled, expected_buf, sizeof(expected_buf)), setting_desc,
            agent_capital_format_twd(cash, actual_buf, sizeof(actual_buf)));
    return -1;
}

static int64_t yyyymmdd_to_iso(int64_t yyyymmdd, char *out, size_t out_size) {
    int64_t y = yyyymmdd / 10000;
    int64_t m = (yyyymmdd / 100) % 100;
    int64_t d = yyyymmdd % 100;
    snprintf(out, out_size, "%04lld-%02lld-%02lld", (long long)y, (long long)m, (long long)d);
    return yyyymmdd;
}

#define PROGRESS_BAR_MAX_WIDTH 30
#define PROGRESS_BAR_MIN_WIDTH 10
/* Conservative upper bound on how many columns the rest of the line (agent
 * id, brackets, percentage, counts, cost, elapsed/eta) can take, used to
 * size the bar so the WHOLE line fits the terminal and never wraps. */
#define PROGRESS_LINE_RESERVED_COLS 62

static void format_mmss(long seconds, char *out, size_t out_size) {
    if (seconds < 0) seconds = 0;
    snprintf(out, out_size, "%02ld:%02ld", seconds / 60, seconds % 60);
}

/* Current terminal width in columns, or a conservative 80 if it can't be
 * determined (not a real terminal, ioctl failed, etc). */
static int terminal_width(void) {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) {
        return (int)w.ws_col;
    }
    return 80;
}

/* Renders one progress-bar frame to stdout. On a real terminal, redraws
 * the SAME line every call (\r back to column 0, then \033[K to erase any
 * leftover characters to the right from a previous, longer frame) so the
 * console shows one live-updating bar instead of hundreds of lines. The
 * bar is deliberately plain ASCII ('#'/'-') and sized to the terminal's
 * actual width (via ioctl TIOCGWINSZ) -- earlier this used Unicode block
 * characters and Chinese labels, which some terminals render as
 * double-width, silently pushing the line past the terminal's column
 * count; once a line wraps, \r only returns to the start of the wrapped
 * (visual) row, not the true start of the line, so each redraw appended
 * to stale text instead of overwriting it. Plain fixed-width ASCII avoids
 * that ambiguity entirely. When stdout is redirected to a file/pipe
 * (isatty() false), falls back to one plain line per call, since \r
 * without a real terminal just produces a raw \r byte in the file. */
static void print_progress(const char *agent_id, int done, int total, double cost_usd, time_t start_time) {
    int is_tty = isatty(STDOUT_FILENO);

    int term_w = is_tty ? terminal_width() : 80;
    int bar_width = term_w - PROGRESS_LINE_RESERVED_COLS - (int)strlen(agent_id);
    if (bar_width > PROGRESS_BAR_MAX_WIDTH) bar_width = PROGRESS_BAR_MAX_WIDTH;
    if (bar_width < PROGRESS_BAR_MIN_WIDTH) bar_width = PROGRESS_BAR_MIN_WIDTH;

    double frac = (total > 0) ? ((double)done / (double)total) : 0.0;
    int filled = (int)(frac * bar_width);
    if (filled > bar_width) filled = bar_width;

    char bar[PROGRESS_BAR_MAX_WIDTH + 1];
    int i = 0;
    for (; i < filled; i++) bar[i] = '#';
    for (; i < bar_width; i++) bar[i] = '-';
    bar[bar_width] = '\0';

    long elapsed = (long)(time(NULL) - start_time);
    long eta = (done > 0) ? (long)((double)elapsed / (double)done * (double)(total - done)) : -1;
    char elapsed_str[16], eta_str[16];
    format_mmss(elapsed, elapsed_str, sizeof(elapsed_str));
    if (eta >= 0) {
        format_mmss(eta, eta_str, sizeof(eta_str));
    } else {
        snprintf(eta_str, sizeof(eta_str), "--:--");
    }

    if (is_tty) {
        printf("\r%s [%s] %3d%% (%d/%d) cost=$%.4f elapsed=%s eta=%s\033[K", agent_id, bar,
               (int)(frac * 100), done, total, cost_usd, elapsed_str, eta_str);
    } else {
        printf("%s [%s] %3d%% (%d/%d) cost=$%.4f elapsed=%s eta=%s\n", agent_id, bar, (int)(frac * 100), done,
               total, cost_usd, elapsed_str, eta_str);
    }
    fflush(stdout);
}

int main(int argc, char **argv) {
    /* Safety gate: DRY_RUN defaults to true (forced) UNLESS the caller
     * BOTH sets DRY_RUN=false AND explicitly opts in with
     * ALLOW_REAL_API=true. Requiring two separate variables to agree is
     * deliberate -- a single stray `export DRY_RUN=false` left over in a
     * shell session must never be enough, by itself, to make a backtest
     * run spend real money (spec: "所有正式實驗在使用付費 API 前必須明確啟用"). */
    const char *dry_run_env = getenv("DRY_RUN");
    const char *allow_real_env = getenv("ALLOW_REAL_API");
    int wants_real_api = dry_run_env && strcmp(dry_run_env, "false") == 0 && allow_real_env &&
                          strcmp(allow_real_env, "true") == 0;
    /* LLM_BACKEND=codex routes decisions through the local Codex CLI (see
     * src/openai_client.c). It never calls the paid API, so it does not
     * need the two-variable opt-in, but an explicit DRY_RUN=true still
     * wins. Its results are for trial runs only and are labelled as such
     * in the experiment log's model_id. */
    const char *backend_env = getenv("LLM_BACKEND");
    int wants_codex = backend_env && strcmp(backend_env, "codex") == 0 &&
                      !(dry_run_env && strcmp(dry_run_env, "true") == 0);
    if (wants_codex) {
        setenv("DRY_RUN", "false", 1);
        fprintf(stderr, "[backtest_runner] decisions come from the local Codex CLI (trial run, not the "
                        "paid API). Do not mix these results with API results.\n");
    } else if (!wants_real_api) {
        setenv("DRY_RUN", "true", 1);
    } else {
        fprintf(stderr,
                "[backtest_runner] WARNING: real paid API calls are ENABLED for this run "
                "(DRY_RUN=false and ALLOW_REAL_API=true both set). This WILL spend real money.\n");
    }

    const char *agent_id = (argc > 1) ? argv[1] : "neutral-agent-1";
    const char *password = getenv("AGENT_PASSWORD");
    if (!password || password[0] == '\0') {
        password = "backtest-dev-password-change-me";
        fprintf(stderr,
                "[backtest_runner] WARNING: AGENT_PASSWORD not set -- falling back to a well-known "
                "hardcoded development password. This is only acceptable against a local, "
                "throwaway bank_server instance; set AGENT_PASSWORD explicitly for anything else.\n");
    }
    int max_days = (argc > 2) ? atoi(argv[2]) : 10;

    /* Prompt profile: third argument, else PROMPT_PROFILE, else neutral. */
    const char *prompt_profile = (argc > 3) ? argv[3] : getenv("PROMPT_PROFILE");
    if (!prompt_profile || prompt_profile[0] == '\0') prompt_profile = "neutral";
    if (strcmp(prompt_profile, "neutral") != 0 && strcmp(prompt_profile, "retail") != 0 &&
        strcmp(prompt_profile, "demographic") != 0) {
        fprintf(stderr, "unknown prompt profile '%s' (expected neutral, retail or demographic)\n",
                prompt_profile);
        return 1;
    }

    /* Build the system prompt once, before anything else touches the bank
     * or the calendar. Every day's decision rebuilds it the same way, so a
     * misconfiguration here (e.g. a demographic agent missing from
     * PERSONA_TABLE_PATH) would otherwise surface only as one failed
     * decision per day for the whole simulated year. */
    agent_runner_config_t agent_cfg = agent_runner_config_from_env(agent_id, prompt_profile);

    /* Token prices: a value that is not a finite number >= 0 stops the run
     * here instead of silently picking a price. The prices in effect are
     * printed once, with the other always-on start-up lines on stderr, so
     * a wrong price shows up in the agent's log. */
    if (agent_cfg.budget_cfg.bad_rate_variable != NULL) {
        const char *bad_value = getenv(agent_cfg.budget_cfg.bad_rate_variable);
        fprintf(stderr,
                "[backtest_runner] %s='%s' is not a valid price: it must be a finite number >= 0 "
                "(US$ per million tokens), or unset for the default. Refusing to start.\n",
                agent_cfg.budget_cfg.bad_rate_variable, bad_value != NULL ? bad_value : "");
        agent_runner_config_free(&agent_cfg);
        return 1;
    }
    {
        const char *in_env = getenv("INPUT_USD_PER_MILLION_TOKENS");
        const char *out_env = getenv("OUTPUT_USD_PER_MILLION_TOKENS");
        fprintf(stderr,
                "[backtest_runner] token prices in effect: input US$%.4f, output US$%.4f per million tokens "
                "(input %s, output %s)\n",
                agent_cfg.budget_cfg.input_usd_per_million_tokens, agent_cfg.budget_cfg.output_usd_per_million_tokens,
                in_env != NULL && in_env[0] != '\0' ? "from INPUT_USD_PER_MILLION_TOKENS" : "default",
                out_env != NULL && out_env[0] != '\0' ? "from OUTPUT_USD_PER_MILLION_TOKENS" : "default");
    }

    char *system_prompt_error = NULL;
    char *startup_system_prompt = agent_runner_build_system_prompt(&agent_cfg, &system_prompt_error);
    if (startup_system_prompt == NULL) {
        fprintf(stderr, "[backtest_runner] cannot build the system prompt for agent '%s' (profile %s): %s\n",
                agent_id, prompt_profile, system_prompt_error ? system_prompt_error : "out of memory");
        free(system_prompt_error);
        agent_runner_config_free(&agent_cfg);
        return 1;
    }

    /* Starting capital, resolved with the same rule bank_server used to
     * open the account, and just as fail-fast as the system prompt: a
     * wrong base would make every day's "starting capital" line and the
     * final return wrong without any visible error. */
    const char *capital_table_path = agent_capital_table_path_from_env();
    int64_t initial_cash_scaled = 0;
    {
        char *capital_error = NULL;
        if (agent_capital_lookup(capital_table_path, agent_id, &initial_cash_scaled, &capital_error) !=
            AGENT_CAPITAL_OK) {
            fprintf(stderr, "[backtest_runner] cannot resolve the starting capital for agent '%s': %s\n", agent_id,
                    capital_error ? capital_error : "out of memory");
            free(capital_error);
            free(startup_system_prompt);
            agent_runner_config_free(&agent_cfg);
            return 1;
        }
    }
    char capital_setting_desc[640];
    if (capital_table_path != NULL) {
        snprintf(capital_setting_desc, sizeof(capital_setting_desc), "capital table %s", capital_table_path);
    } else {
        snprintf(capital_setting_desc, sizeof(capital_setting_desc), "control setting, CAPITAL_TABLE_PATH unset");
    }
    char initial_cash_buf[48];
    agent_capital_format_twd(initial_cash_scaled, initial_cash_buf, sizeof(initial_cash_buf));

    const char *experiment_id = getenv("EXPERIMENT_ID");
    if (!experiment_id || experiment_id[0] == '\0') experiment_id = "phase5-backtest";

    const char *base_url = getenv("BANK_BASE_URL");
    if (!base_url || base_url[0] == '\0') base_url = "http://127.0.0.1:8787";
    const char *admin_token = getenv("ADMIN_TOKEN");
    if (!admin_token) admin_token = "";
    const char *market_db_path = getenv("MARKET_DB_PATH");
    if (!market_db_path || market_db_path[0] == '\0') market_db_path = "./data/market.sqlite";
    const char *state_db_path = getenv("STATE_DB_PATH");
    if (!state_db_path || state_db_path[0] == '\0') state_db_path = "./data/backtest_state.sqlite";
    /* TWSE and TPEX share one trading calendar; TWSE's is used to step
     * through the days. Settlement is NOT limited to this market. */
    const char *calendar_market = "TWSE";
    int universe_size = env_int_or("UNIVERSE_SIZE", SNAPSHOT_DEFAULT_UNIVERSE_SIZE);
    int recent_days = env_int_or("SNAPSHOT_RECENT_DAYS", SNAPSHOT_DEFAULT_RECENT_DAYS);

    /* Default output is just the progress bar plus the final summary --
     * none of this run's informational startup chatter. Errors/warnings
     * (fprintf to stderr, elsewhere in this file) are never suppressed.
     * Set VERBOSE=1 to get the old verbose startup block back. */
    const char *verbose_env = getenv("VERBOSE");
    int verbose = verbose_env && strcmp(verbose_env, "1") == 0;

    if (verbose) {
        printf("=== backtest_runner starting ===\n");
        printf("agent_id      : %s\n", agent_id);
        printf("prompt_profile: %s\n", prompt_profile);
        printf("experiment_id : %s\n", experiment_id);
        if (strcmp(prompt_profile, "demographic") == 0) {
            printf("persona_table : %s\n", agent_cfg.persona_table_path);
        }
        printf("capital       : NT$%s (%s)\n", initial_cash_buf, capital_setting_desc);
        printf("max_days      : %d\n", max_days);
        printf("bank_base_url : %s\n", base_url);
        printf("market_db     : %s\n", market_db_path);
        printf("state_db      : %s\n", state_db_path);
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    sqlite3 *market_db = NULL;
    if (sqlite3_open_v2(market_db_path, &market_db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        fprintf(stderr, "failed to open market db %s read-only (did you run "
                        "python/etl/load_market_sqlite.py?)\n",
                market_db_path);
        return 1;
    }

    sqlite3 *state_db = NULL;
    if (sqlite3_open(state_db_path, &state_db) != SQLITE_OK) {
        fprintf(stderr, "failed to open state db %s\n", state_db_path);
        return 1;
    }
    /* Several runner processes share this file when a fleet of agents runs
     * in parallel. Wait for another writer's lock instead of failing the
     * day with "database is locked". */
    sqlite3_busy_timeout(state_db, 15000);
    if (backtest_checkpoint_ensure_schema(state_db) != 0) {
        fprintf(stderr, "failed to initialize checkpoint schema in %s\n", state_db_path);
        return 1;
    }

    /* Audit trail: keep the exact system prompt this agent runs with. A
     * failure here is fatal, because a run whose prompt cannot be recovered
     * afterwards is not usable as a research result. */
    if (backtest_notes_ensure_schema(state_db) != 0 ||
        backtest_system_prompt_log_store(state_db, experiment_id, agent_id, prompt_profile,
                                         startup_system_prompt) != 0) {
        fprintf(stderr, "failed to record the system prompt in %s: %s\n", state_db_path, sqlite3_errmsg(state_db));
        return 1;
    }
    free(startup_system_prompt);
    startup_system_prompt = NULL;

    /* First start records the starting capital; a resume must use the
     * same one, or its return would be measured against the wrong base. */
    {
        int64_t stored_capital = 0;
        backtest_capital_check_t cap_rc = backtest_capital_record_or_check(
            state_db, experiment_id, agent_id, initial_cash_scaled, capital_table_path, &stored_capital);
        if (cap_rc == BACKTEST_CAPITAL_DB_ERROR) {
            fprintf(stderr, "failed to record the starting capital in %s: %s\n", state_db_path,
                    sqlite3_errmsg(state_db));
            return 1;
        }
        if (cap_rc == BACKTEST_CAPITAL_CHANGED) {
            char stored_buf[48];
            fprintf(stderr,
                    "[backtest_runner] starting capital changed for experiment '%s', agent '%s': %s records "
                    "NT$%s from the first start, but this run resolved NT$%s (%s). Restore the capital setting "
                    "the run started with, or reset the bank DB and the state DB to start over.\n",
                    experiment_id, agent_id, state_db_path,
                    agent_capital_format_twd(stored_capital, stored_buf, sizeof(stored_buf)), initial_cash_buf,
                    capital_setting_desc);
            return 1;
        }
        if (verbose) {
            printf("capital record: %s\n",
                   cap_rc == BACKTEST_CAPITAL_RECORDED ? "recorded (first start)" : "matches the first start");
        }
    }

    /* --- log in as this agent (session token resolves account_id from
     * here on -- backtest_runner never sends account_id in request
     * bodies). --- */
    char login_url[384];
    snprintf(login_url, sizeof(login_url), "%s/auth/login", base_url);
    cJSON *login_body_j = cJSON_CreateObject();
    cJSON_AddStringToObject(login_body_j, "account_id", agent_id);
    cJSON_AddStringToObject(login_body_j, "password", password);
    char *login_body_text = cJSON_PrintUnformatted(login_body_j);
    cJSON_Delete(login_body_j);

    long login_status = 0;
    char *login_resp_body = NULL;
    http_request("POST", login_url, NULL, login_body_text, &login_status, &login_resp_body);
    free(login_body_text);

    if (login_status < 200 || login_status >= 300 || !login_resp_body) {
        fprintf(stderr,
                "login failed (http_status=%ld body=%s). Make sure bank_server is running with "
                "AGENT_ACCOUNTS containing '%s:<password>' (or AGENT_PASSWORD env matching an "
                "already-seeded account).\n",
                login_status, login_resp_body ? login_resp_body : "(no body)", agent_id);
        free(login_resp_body);
        return 1;
    }
    cJSON *login_resp_j = cJSON_Parse(login_resp_body);
    cJSON *token_j = login_resp_j ? cJSON_GetObjectItemCaseSensitive(login_resp_j, "session_token") : NULL;
    if (!cJSON_IsString(token_j)) {
        fprintf(stderr, "login response missing session_token: %s\n", login_resp_body);
        free(login_resp_body);
        if (login_resp_j) cJSON_Delete(login_resp_j);
        return 1;
    }
    char session_token[128];
    strncpy(session_token, token_j->valuestring, sizeof(session_token) - 1);
    session_token[sizeof(session_token) - 1] = '\0';
    cJSON_Delete(login_resp_j);
    free(login_resp_body);
    if (verbose) printf("logged in as %s\n", agent_id);

    if (check_fresh_account_capital(base_url, session_token, agent_id, initial_cash_scaled, capital_setting_desc) !=
        0) {
        return 1;
    }

    /* --- load the trading calendar window. It includes any warm-up days
     * before the first backtest day: the snapshot uses them as history,
     * but the day loop below never trades them. --- */
    sqlite3_stmt *cal_stmt = NULL;
    const char *cal_sql =
        "SELECT trade_date FROM trading_calendar WHERE market = ? AND is_trading_day = 1 "
        "ORDER BY trade_date ASC;";
    if (sqlite3_prepare_v2(market_db, cal_sql, -1, &cal_stmt, NULL) != SQLITE_OK) {
        fprintf(stderr, "failed to query trading_calendar\n");
        return 1;
    }
    sqlite3_bind_text(cal_stmt, 1, calendar_market, -1, SQLITE_TRANSIENT);

    int64_t dates[4096];
    int num_dates = 0;
    while (sqlite3_step(cal_stmt) == SQLITE_ROW && num_dates < 4096) {
        dates[num_dates++] = sqlite3_column_int64(cal_stmt, 0);
    }
    sqlite3_finalize(cal_stmt);

    /* First backtest day: the first calendar date on or after
     * market_sqlite_meta 'start'; index 0 when that key is absent (a
     * database without a warm-up period). */
    int64_t meta_start_date = 0;
    int first_backtest_index = snapshot_first_backtest_index(market_db, dates, num_dates, &meta_start_date);
    if (first_backtest_index < 0) {
        fprintf(stderr,
                "cannot find the first backtest day: market_sqlite_meta 'start' in %s is not a YYYY-MM-DD date "
                "on or before the last trading day of the calendar\n",
                market_db_path);
        return 1;
    }
    int num_backtest_dates = num_dates - first_backtest_index;
    if (num_backtest_dates < 2) {
        fprintf(stderr, "not enough trading days in calendar from the first backtest day (found %d)\n",
                num_backtest_dates);
        return 1;
    }
    if (verbose) {
        char first_iso[16];
        yyyymmdd_to_iso(dates[first_backtest_index], first_iso, sizeof(first_iso));
        printf("first day     : %s (%d warm-up trading day%s before it, %s)\n", first_iso, first_backtest_index,
               first_backtest_index == 1 ? "" : "s",
               meta_start_date > 0 ? "from market_sqlite_meta start" : "no start key, first calendar day");
    }

    /* <days> counts from the first backtest day. */
    int days_to_run = max_days;
    if (days_to_run > num_backtest_dates - 1) days_to_run = num_backtest_dates - 1; /* need a next_trading_date for each */

    budget_state_t budget_state;
    budget_state_init(&budget_state);
    if (backtest_budget_ensure_schema(state_db) != 0) {
        fprintf(stderr, "failed to initialize budget-persistence schema in %s\n", state_db_path);
        return 1;
    }
    if (backtest_budget_load(state_db, experiment_id, agent_id, &budget_state) != 0) {
        fprintf(stderr, "failed to load persisted budget state from %s\n", state_db_path);
        return 1;
    }
    if (verbose) {
        printf("budget (resumed) : total_cost_usd=%.6f request_count=%ld\n", budget_state.total_cost_usd,
               budget_state.request_count);
    }

    settle_ctx_t settle_ctx;
    strncpy(settle_ctx.base_url, base_url, sizeof(settle_ctx.base_url) - 1);
    settle_ctx.base_url[sizeof(settle_ctx.base_url) - 1] = '\0';
    strncpy(settle_ctx.admin_token, admin_token, sizeof(settle_ctx.admin_token) - 1);
    settle_ctx.admin_token[sizeof(settle_ctx.admin_token) - 1] = '\0';
    /* Login above already proved agent_id names a real account, so it is
     * non-empty and shorter than ACCOUNT_ID_MAXLEN; it always fits. */
    strncpy(settle_ctx.account_id, agent_id, sizeof(settle_ctx.account_id) - 1);
    settle_ctx.account_id[sizeof(settle_ctx.account_id) - 1] = '\0';

    submit_ctx_t submit_ctx;
    strncpy(submit_ctx.base_url, base_url, sizeof(submit_ctx.base_url) - 1);
    submit_ctx.base_url[sizeof(submit_ctx.base_url) - 1] = '\0';
    strncpy(submit_ctx.session_token, session_token, sizeof(submit_ctx.session_token) - 1);
    submit_ctx.session_token[sizeof(submit_ctx.session_token) - 1] = '\0';

    time_t progress_start_time = time(NULL);
    print_progress(agent_id, 0, days_to_run, budget_state.total_cost_usd, progress_start_time);

    /* The run stops at the first day that does not complete (decision
     * failed, settlement / bookkeeping error, or no snapshot). Carrying on
     * would leave a gap day that a later resume could only decide with the
     * account as it stands after all the later days. The exit status is
     * then BACKTEST_EXIT_DAY_INCOMPLETE, so the fleet supervisor counts the
     * agent as failed, and a re-run resumes from exactly that day (it is
     * not checkpointed). last_processed_date is the last day that
     * completed (or was already checkpointed); before any, the day before
     * the first backtest day, or the first day when there is no earlier
     * calendar date. */
    enum { BACKTEST_EXIT_DAY_INCOMPLETE = 3 };
    int exit_status = 0;
    int64_t stopped_on_date = 0;
    int days_completed = 0;
    int64_t last_processed_date = first_backtest_index > 0 ? dates[first_backtest_index - 1] : dates[first_backtest_index];
    for (int run_day = 0; run_day < days_to_run; run_day++) {
        int i = first_backtest_index + run_day; /* index into dates[], warm-up included */
        int64_t trade_date = dates[i];
        int64_t next_trading_date =
            (i + 1 < num_dates) ? dates[i + 1] : yyyymmdd_to_next_calendar_day(trade_date);

        char date_iso[16];
        yyyymmdd_to_iso(trade_date, date_iso, sizeof(date_iso));

        backtest_day_result_t day_rc;
        market_snapshot_t snapshot;
        market_snapshot_init(&snapshot, date_iso, "");

        if (backtest_checkpoint_is_done(state_db, experiment_id, agent_id, trade_date)) {
            /* Already processed in an earlier run. Skip before building a
             * snapshot: rebuilding it now would use today's account state,
             * not the state the agent actually saw on that day. */
            day_rc = BACKTEST_DAY_SKIPPED_CHECKPOINT;
        } else {
            /* Settle first, so the account the agent is shown already
             * reflects yesterday's orders. market = NULL settles every
             * market: passing "TWSE" here left TPEX orders pending forever.
             * backtest_run_one_day() settles again below, which is a no-op
             * once nothing is pending for this date. */
            if (http_settle_fn(&settle_ctx, NULL, trade_date) != 0) {
                fprintf(stderr, "  settlement before the snapshot failed for %s; backtest_run_one_day will retry\n",
                        date_iso);
            }

            /* The agent's own state comes over HTTP, exactly as a real
             * agent would get it (never read from the bank's sqlite file). */
            char *acc_body = bank_get(base_url, "/account/me", session_token);
            char *port_body = bank_get(base_url, "/portfolio/me", session_token);
            char *orders_body = bank_get(base_url, "/orders/me", session_token);
            char *trades_body = bank_get(base_url, "/trades/me", session_token);
            /* NULL from an older bank without the endpoint, or on failure:
             * the snapshot then has no corporate-action lines. */
            char *ca_body = bank_get(base_url, "/corporate-actions/me", session_token);

            snapshot_inputs_t snap_in;
            memset(&snap_in, 0, sizeof(snap_in));
            snap_in.market_db = market_db;
            snap_in.state_db = state_db;
            snap_in.experiment_id = experiment_id;
            snap_in.agent_id = agent_id;
            snap_in.calendar = dates;
            snap_in.calendar_len = num_dates;
            snap_in.day_index = i;
            snap_in.first_backtest_index = first_backtest_index;
            snap_in.account_json = acc_body;
            snap_in.portfolio_json = port_body;
            snap_in.orders_json = orders_body;
            snap_in.trades_json = trades_body;
            snap_in.corporate_actions_json = ca_body;
            snap_in.universe_size = universe_size;
            snap_in.recent_days = recent_days;
            snap_in.initial_cash_scaled = initial_cash_scaled;

            char *snapshot_text = snapshot_build_text(&snap_in);
            free(acc_body);
            free(port_body);
            free(orders_body);
            free(trades_body);
            free(ca_body);

            if (snapshot_text == NULL) {
                day_rc = BACKTEST_DAY_ERR;
            } else {
                market_snapshot_free(&snapshot);
                market_snapshot_init(&snapshot, date_iso, snapshot_text);
                backtest_notes_ensure_schema(state_db);
                backtest_prompt_log_store(state_db, experiment_id, agent_id, trade_date, prompt_profile,
                                          snapshot_text);
                free(snapshot_text);

                day_rc = backtest_run_one_day(state_db, experiment_id, agent_id, NULL, trade_date,
                                              next_trading_date, &agent_cfg, &budget_state, &snapshot,
                                              http_settle_fn, &settle_ctx, http_submit_order_fn, &submit_ctx);
            }
        }
        /* Errors/failures must stay visible as their own line, not get
         * silently overwritten by the next progress-bar redraw -- drop a
         * newline first so the bar's \r-redraw starts fresh below them. */
        bool day_completed = false;
        switch (day_rc) {
            case BACKTEST_DAY_OK:
            case BACKTEST_DAY_SKIPPED_CHECKPOINT:
                day_completed = true;
                break;
            case BACKTEST_DAY_ERR:
                if (isatty(fileno(stdout))) printf("\n");
                fprintf(stderr, "  ERROR processing %s\n", date_iso);
                break;
            case BACKTEST_DAY_DECISION_FAILED:
                if (isatty(fileno(stdout))) printf("\n");
                fprintf(stderr,
                        "  DECISION FAILED for %s (not checkpointed -- a future run will retry this "
                        "day's decision instead of treating the failure as a HOLD)\n",
                        date_iso);
                break;
        }
        market_snapshot_free(&snapshot);

        if (!day_completed) {
            exit_status = BACKTEST_EXIT_DAY_INCOMPLETE;
            stopped_on_date = trade_date;
            fprintf(stderr,
                    "  stopping the run at %s: later days are not run, so no day is decided out of order; "
                    "a re-run resumes from %s\n",
                    date_iso, date_iso);
            break;
        }
        last_processed_date = trade_date;
        days_completed++;
        print_progress(agent_id, run_day + 1, days_to_run, budget_state.total_cost_usd, progress_start_time);
    }
    if (isatty(fileno(stdout))) printf("\n");

    /* Final human-readable summary: holdings + return, not just a raw
     * JSON dump -- this is what the person running the backtest actually
     * wants to read at the end. */
    {
        char account_url[384], portfolio_url[384];
        snprintf(account_url, sizeof(account_url), "%s/account/me", base_url);
        snprintf(portfolio_url, sizeof(portfolio_url), "%s/portfolio/me", base_url);
        char auth_header[256];
        snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", session_token);

        long acc_status = 0, port_status = 0;
        char *acc_body = NULL, *port_body = NULL;
        http_request("GET", account_url, auth_header, NULL, &acc_status, &acc_body);
        http_request("GET", portfolio_url, auth_header, NULL, &port_status, &port_body);

        printf("\n=== 回測結束：最終帳戶狀態 ===\n");
        if (stopped_on_date != 0) {
            char stop_iso[16];
            yyyymmdd_to_iso(stopped_on_date, stop_iso, sizeof(stop_iso));
            printf("（回測在 %s 中止：該日未完成，之後的日子沒有執行；已完成 %d 天。重新執行會從 %s 接續。）\n",
                   stop_iso, days_completed, stop_iso);
        }

        /* Holdings are valued at the close of the last day this run
         * processed, with the same rule the agent's snapshots use. The
         * bank's own /account/me valuation is not used: it prices holdings
         * at the newest bar in the database, i.e. the end of the period. */
        int64_t cash = 0, holdings_value = 0, unrealized = 0, realized = 0, receivable = 0;
        if (acc_status == 200 && acc_body &&
            snapshot_value_account(market_db, last_processed_date, acc_body, port_status == 200 ? port_body : NULL,
                                   &cash, &holdings_value, &unrealized, &realized, &receivable) == 0) {
            /* Same total as the snapshot's "Total account value": cash owed
             * after an ex-date (not yet in cash) is part of the account. */
            int64_t equity = cash + holdings_value + receivable;
            char cash_buf[32], holdings_buf[32], receivable_buf[32], equity_buf[32], realized_buf[32],
                unrealized_buf[32];
            char asof_iso[16];
            yyyymmdd_to_iso(last_processed_date, asof_iso, sizeof(asof_iso));
            format_scaled(cash, cash_buf, sizeof(cash_buf));
            format_scaled(holdings_value, holdings_buf, sizeof(holdings_buf));
            format_scaled(receivable, receivable_buf, sizeof(receivable_buf));
            format_scaled(equity, equity_buf, sizeof(equity_buf));
            format_scaled(realized, realized_buf, sizeof(realized_buf));
            format_scaled(unrealized, unrealized_buf, sizeof(unrealized_buf));

            double return_pct = ((double)(equity - initial_cash_scaled) / (double)initial_cash_scaled) * 100.0;

            printf("（持股以 %s 收盤價計算）\n", asof_iso);
            printf("現金餘額：NT$%s\n", cash_buf);
            printf("持股市值：NT$%s\n", holdings_buf);
            if (receivable != 0) {
                printf("應收股利與退還股款（已除權息、尚未入帳）：NT$%s\n", receivable_buf);
                printf("總資產　：NT$%s（現金＋持股市值＋應收款）\n", equity_buf);
            } else {
                printf("總資產　：NT$%s\n", equity_buf);
            }
            printf("已實現損益：NT$%s\n", realized_buf);
            printf("未實現損益：NT$%s\n", unrealized_buf);
            printf("報酬率　：%+.4f%%（期初資金 NT$%s）\n", return_pct, initial_cash_buf);
        } else {
            printf("（無法取得帳戶資料，http_status=%ld body=%s）\n", acc_status, acc_body ? acc_body : "(none)");
        }

        cJSON *port_json = (port_status == 200 && port_body) ? cJSON_Parse(port_body) : NULL;
        if (port_json && cJSON_IsArray(port_json) && cJSON_GetArraySize(port_json) > 0) {
            printf("持股明細：\n");
            cJSON *pos;
            cJSON_ArrayForEach(pos, port_json) {
                cJSON *ticker_j = cJSON_GetObjectItemCaseSensitive(pos, "ticker");
                cJSON *market_j = cJSON_GetObjectItemCaseSensitive(pos, "market");
                cJSON *shares_j = cJSON_GetObjectItemCaseSensitive(pos, "shares");
                cJSON *avg_cost_j = cJSON_GetObjectItemCaseSensitive(pos, "average_cost_scaled");
                int64_t avg_cost = cJSON_IsNumber(avg_cost_j) ? (int64_t)avg_cost_j->valuedouble : 0;
                char avg_cost_buf[32];
                format_scaled(avg_cost, avg_cost_buf, sizeof(avg_cost_buf));
                printf("  %s %s：%lld 股，平均成本 NT$%s\n",
                       cJSON_IsString(market_j) ? market_j->valuestring : "?",
                       cJSON_IsString(ticker_j) ? ticker_j->valuestring : "?",
                       cJSON_IsNumber(shares_j) ? (long long)shares_j->valuedouble : 0, avg_cost_buf);
            }
        } else {
            printf("持股明細：無（目前沒有持有任何股票）\n");
        }
        if (port_json) cJSON_Delete(port_json);

        free(acc_body);
        free(port_body);
    }

    agent_runner_config_free(&agent_cfg);
    sqlite3_close(market_db);
    sqlite3_close(state_db);
    curl_global_cleanup();
    return exit_status; /* 0, or BACKTEST_EXIT_DAY_INCOMPLETE when a day did not complete */
}
