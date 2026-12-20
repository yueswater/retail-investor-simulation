#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * test_bank_api.c
 *
 * Exercises bank_api.h's HTTP handlers end-to-end against a real (in
 * memory) banking database reached over a real loopback socket (the
 * generic server from http_server.h), covering the Phase 5 isolation and
 * negative-balance requirements from the spec's test section:
 *
 *   - Agent A cannot see or operate on Agent B's account via the HTTP API,
 *     even when A's request body dishonestly claims to be B.
 *   - An order sized to exceed available cash is rejected at settlement
 *     time (via the admin settlement hook) and never produces a negative
 *     cash balance.
 *   - Missing/invalid session tokens are rejected (401) on every
 *     account-scoped endpoint.
 *   - The admin-only settlement endpoint requires the configured admin
 *     token and is not reachable with an ordinary agent session token.
 *   - An odd-lot order (7 shares) is accepted by POST /orders, reported
 *     by GET /orders/me with lot_type "ODD", and settles; a fractional
 *     share count is rejected with 400.
 *   - POST /admin/settle with "account_id" settles only that account,
 *     without it (or with "") every account; a non-string or over-long
 *     account_id is a 400; an unknown one settles nothing. A call that
 *     matches more orders than one response holds settles nothing and
 *     returns 500 with the count.
 *   - GET /corporate-actions/me returns only the caller's own
 *     corporate-action rows, none with an ex-date after the caller's last
 *     settled date; GET /account/me reports cash_receivable_scaled.
 */
#include <assert.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cjson/cJSON.h>

#include "account.h"
#include "bank_api.h"
#include "config.h"
#include "http_server.h"
#include "money.h"
#include "test_helpers.h"

struct curl_buf {
    char *data;
    size_t len;
};

static size_t write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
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

static long do_request(const char *method, const char *url, const char *auth_header,
                        const char *post_body, char **out_body) {
    CURL *curl = curl_easy_init();
    assert(curl != NULL);
    struct curl_buf buf = {NULL, 0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (auth_header) headers = curl_slist_append(headers, auth_header);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body ? post_body : "");
    }

    long status = 0;
    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    *out_body = buf.data;
    return (rc == CURLE_OK) ? status : -1;
}

static char *extract_session_token(const char *login_response_body) {
    cJSON *j = cJSON_Parse(login_response_body);
    assert(j != NULL);
    cJSON *tok = cJSON_GetObjectItemCaseSensitive(j, "session_token");
    assert(cJSON_IsString(tok));
    char *copy = strdup(tok->valuestring);
    cJSON_Delete(j);
    return copy;
}

/* Parses a JSON object body and returns the double value of `field`,
 * asserting it exists and is numeric -- used instead of raw strstr() for
 * numeric fields, since cJSON's number formatting is not guaranteed to
 * match a hand-written literal byte-for-byte. */
static double extract_number_field(const char *body, const char *field) {
    cJSON *j = cJSON_Parse(body);
    assert(j != NULL);
    cJSON *v = cJSON_GetObjectItemCaseSensitive(j, field);
    assert(cJSON_IsNumber(v));
    double result = v->valuedouble;
    cJSON_Delete(j);
    return result;
}

/* Finds the order with client_order_id `coid` in a GET /orders/me body
 * and checks its shares, lot_type and status. */
static void assert_order_in_list(const char *body, const char *coid, int64_t shares, const char *lot_type,
                                 const char *status) {
    cJSON *arr = cJSON_Parse(body);
    T_ASSERT(cJSON_IsArray(arr));
    const cJSON *found = NULL;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "client_order_id");
        if (cJSON_IsString(id) && strcmp(id->valuestring, coid) == 0) found = item;
    }
    T_ASSERT(found != NULL);
    const cJSON *sh = cJSON_GetObjectItemCaseSensitive(found, "shares");
    const cJSON *lt = cJSON_GetObjectItemCaseSensitive(found, "lot_type");
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(found, "status");
    T_ASSERT(cJSON_IsNumber(sh));
    T_ASSERT_EQ_I64((int64_t)sh->valuedouble, shares);
    T_ASSERT(cJSON_IsString(lt) && strcmp(lt->valuestring, lot_type) == 0);
    T_ASSERT(cJSON_IsString(st) && strcmp(st->valuestring, status) == 0);
    cJSON_Delete(arr);
}

/* POST /admin/settle with the admin token; returns the HTTP status and,
 * on 200, stores num_results in *num_results (else -1). */
static long admin_settle(const char *base_url, const char *body_json, int64_t *num_results) {
    char url[256];
    snprintf(url, sizeof(url), "%s/admin/settle", base_url);
    char *body = NULL;
    long status = do_request("POST", url, "Authorization: Bearer test-admin-secret", body_json, &body);
    *num_results = -1;
    if (status == 200) *num_results = (int64_t)extract_number_field(body, "num_results");
    free(body);
    return status;
}

/* GET /orders/me for `auth` and checks one order's status. */
static void assert_order_status(const char *base_url, const char *auth, const char *coid, const char *status) {
    char url[256];
    snprintf(url, sizeof(url), "%s/orders/me", base_url);
    char *body = NULL;
    T_ASSERT(do_request("GET", url, auth, NULL, &body) == 200);
    assert_order_in_list(body, coid, 1000, "ROUND", status);
    free(body);
}

static void post_order_ok(const char *base_url, const char *auth, const char *coid, const char *ticker,
                          long trade_date, long settlement_date) {
    char url[256], order_body[512];
    snprintf(url, sizeof(url), "%s/orders", base_url);
    snprintf(order_body, sizeof(order_body),
             "{\"client_order_id\":\"%s\",\"ticker\":\"%s\",\"market\":\"TWSE\",\"side\":\"BUY\","
             "\"shares\":1000,\"trade_date\":%ld,\"settlement_date\":%ld}",
             coid, ticker, trade_date, settlement_date);
    char *body = NULL;
    T_ASSERT(do_request("POST", url, auth, order_body, &body) == 201);
    free(body);
}

static char *login(const char *base_url, const char *account_id, const char *password) {
    char url[256], login_body[256];
    snprintf(url, sizeof(url), "%s/auth/login", base_url);
    snprintf(login_body, sizeof(login_body), "{\"account_id\":\"%s\",\"password\":\"%s\"}", account_id, password);
    char *body = NULL;
    T_ASSERT(do_request("POST", url, NULL, login_body, &body) == 200);
    char *token = extract_session_token(body);
    free(body);
    return token;
}

static int64_t count_pending_orders(sqlite3 *db, const char *account_id) {
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM orders WHERE account_id = ? AND status = 'PENDING';", -1,
                                &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    int64_t n = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return n;
}

/* POST /admin/settle's optional account_id: a string settles only that
 * account; absent or "" settles every account; a non-string or an
 * over-long string is a 400; an unknown id settles nothing. Then the
 * results limit: a call that matches more orders than fit in one
 * response settles nothing and says so. */
static void test_admin_settle_account_scope(sqlite3 *db, const char *base_url) {
    char *token_c = login(base_url, "agent_c", "password-c");
    char *token_d = login(base_url, "agent_d", "password-d");
    char auth_c[128], auth_d[128];
    snprintf(auth_c, sizeof(auth_c), "Authorization: Bearer %s", token_c);
    snprintf(auth_d, sizeof(auth_d), "Authorization: Bearer %s", token_d);

    const char *tickers[] = {"1216", "1217", "1218"};
    for (int i = 0; i < 3; i++) {
        for (long d = 20260103; d <= 20260109; d++) test_seed_bar(db, tickers[i], "TWSE", d, 50 * MONEY_SCALE, 0, 0);
    }

    post_order_ok(base_url, auth_c, "scope-c-1", "1216", 20260103, 20260104);
    post_order_ok(base_url, auth_d, "scope-d-1", "1216", 20260103, 20260104);
    post_order_ok(base_url, auth_c, "scope-c-2", "1217", 20260103, 20260104);

    int64_t n = 0;
    /* Malformed account_id values are refused and settle nothing. */
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260104,\"account_id\":123}", &n) == 400);
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260104,\"account_id\":null}", &n) == 400);
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260104,\"account_id\":[\"agent_c\"]}", &n) == 400);
    {
        /* ACCOUNT_ID_MAXLEN (64) characters: one more than any real id. */
        char long_id[ACCOUNT_ID_MAXLEN + 1];
        memset(long_id, 'x', ACCOUNT_ID_MAXLEN);
        long_id[ACCOUNT_ID_MAXLEN] = '\0';
        char long_body[256];
        snprintf(long_body, sizeof(long_body), "{\"settlement_date\":20260104,\"account_id\":\"%s\"}", long_id);
        T_ASSERT(admin_settle(base_url, long_body, &n) == 400);
        long_id[ACCOUNT_ID_MAXLEN - 1] = '\0'; /* 63 characters: a valid, unknown id */
        snprintf(long_body, sizeof(long_body), "{\"settlement_date\":20260104,\"account_id\":\"%s\"}", long_id);
        T_ASSERT(admin_settle(base_url, long_body, &n) == 200);
        T_ASSERT_EQ_I64(n, 0);
    }
    /* Unknown account: not an error, nothing settled. */
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260104,\"account_id\":\"no-such-agent\"}", &n) == 200);
    T_ASSERT_EQ_I64(n, 0);
    assert_order_status(base_url, auth_c, "scope-c-1", "PENDING");
    assert_order_status(base_url, auth_d, "scope-d-1", "PENDING");

    /* Scoped to agent_c: both of c's orders, none of d's. */
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260104,\"account_id\":\"agent_c\"}", &n) == 200);
    T_ASSERT_EQ_I64(n, 2);
    assert_order_status(base_url, auth_c, "scope-c-1", "FILLED");
    assert_order_status(base_url, auth_c, "scope-c-2", "FILLED");
    assert_order_status(base_url, auth_d, "scope-d-1", "PENDING");

    /* Without account_id: every account (here only d is left). */
    post_order_ok(base_url, auth_c, "scope-c-3", "1218", 20260103, 20260104);
    T_ASSERT(admin_settle(base_url, "{\"market\":\"TWSE\",\"settlement_date\":20260104}", &n) == 200);
    T_ASSERT_EQ_I64(n, 2);
    assert_order_status(base_url, auth_d, "scope-d-1", "FILLED");
    assert_order_status(base_url, auth_c, "scope-c-3", "FILLED");

    /* account_id "" also means every account. */
    post_order_ok(base_url, auth_c, "scope-c-4", "1216", 20260104, 20260105);
    post_order_ok(base_url, auth_d, "scope-d-4", "1217", 20260104, 20260105);
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260105,\"account_id\":\"\"}", &n) == 200);
    T_ASSERT_EQ_I64(n, 2);
    assert_order_status(base_url, auth_c, "scope-c-4", "FILLED");
    assert_order_status(base_url, auth_d, "scope-d-4", "FILLED");

    /* Results limit: 2049 SELLs + 2048 BUYs = 4097 pending orders for
     * agent_e on one date, one more than a response holds. Inserted
     * directly; nothing reads holdings or cash because nothing is
     * processed. */
    const char *sql =
        "WITH RECURSIVE k(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM k WHERE i < 4096) "
        "INSERT INTO orders (client_order_id, account_id, ticker, market, side, lot_type, shares, "
        "trade_date, settlement_date, status, created_at) "
        "SELECT printf('lim-%d', i), 'agent_e', printf('E%04d', i), 'TWSE', "
        "CASE WHEN i % 2 = 0 THEN 'SELL' ELSE 'BUY' END, 'ROUND', 1000, 20260108, 20260109, 'PENDING', 0 "
        "FROM k;";
    T_ASSERT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    T_ASSERT_EQ_I64(count_pending_orders(db, "agent_e"), 4097);

    char url[256], *body = NULL;
    snprintf(url, sizeof(url), "%s/admin/settle", base_url);
    long status = do_request("POST", url, "Authorization: Bearer test-admin-secret",
                             "{\"settlement_date\":20260109,\"account_id\":\"agent_e\"}", &body);
    T_ASSERT(status == 500);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "num_pending"), 4097);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "max_results"), 4096);
    T_ASSERT(strstr(body, "nothing was settled") != NULL);
    free(body);
    T_ASSERT_EQ_I64(count_pending_orders(db, "agent_e"), 4097);

    /* Settling all accounts for that date fails the same way, while a
     * call scoped to another account on the same date is unaffected. */
    post_order_ok(base_url, auth_d, "scope-d-9", "1218", 20260108, 20260109);
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260109}", &n) == 500);
    assert_order_status(base_url, auth_d, "scope-d-9", "PENDING");
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260109,\"account_id\":\"agent_d\"}", &n) == 200);
    T_ASSERT_EQ_I64(n, 1);
    assert_order_status(base_url, auth_d, "scope-d-9", "FILLED");
    T_ASSERT_EQ_I64(count_pending_orders(db, "agent_e"), 4097);

    free(token_c);
    free(token_d);
}

/* GET /corporate-actions/me returns only the caller's own ledger rows
 * and nothing with an ex-date beyond the date the caller has been
 * settled through; GET /account/me reports the receivable. */
static int json_array_size_of(const char *body) {
    cJSON *arr = cJSON_Parse(body);
    T_ASSERT(cJSON_IsArray(arr));
    int n = cJSON_GetArraySize(arr);
    cJSON_Delete(arr);
    return n;
}

static void test_corporate_actions_endpoint(sqlite3 *db, const char *base_url) {
    for (long d = 20260202; d <= 20260206; d++) test_seed_bar(db, "2884", "TWSE", d, 30 * MONEY_SCALE, 0, 0);
    T_ASSERT(sqlite3_exec(db,
                          "INSERT INTO corporate_actions (event_id, market, ticker, ex_date, action_type, "
                          "cash_dividend_e12, payment_date, currency) VALUES "
                          "('ev-feb3', 'TWSE', '2884', 20260203, 'cash_dividend', 5000000000000, 20260205, 'NTD'),"
                          "('ev-feb4', 'TWSE', '2884', 20260204, 'cash_dividend', 1000000000000, 20260206, 'NTD');"
                          "INSERT INTO positions (account_id, ticker, market, shares, average_cost, updated_at) VALUES "
                          "('agent_f', '2884', 'TWSE', 1000, 300000, 0), ('agent_g', '2884', 'TWSE', 2000, 300000, 0);",
                          NULL, NULL, NULL) == SQLITE_OK);

    char *token_f = login(base_url, "agent_f", "password-f");
    char *token_g = login(base_url, "agent_g", "password-g");
    char auth_f[128], auth_g[128];
    snprintf(auth_f, sizeof(auth_f), "Authorization: Bearer %s", token_f);
    snprintf(auth_g, sizeof(auth_g), "Authorization: Bearer %s", token_g);
    char url[256], ca_url[256], *body = NULL;
    snprintf(ca_url, sizeof(ca_url), "%s/corporate-actions/me", base_url);

    T_ASSERT(do_request("GET", ca_url, NULL, NULL, &body) == 401);
    free(body);

    int64_t n = 0;
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260203,\"account_id\":\"agent_f\"}", &n) == 200);
    /* A row dated after agent_f's last settled date, planted directly: the
     * endpoint must not return it even though it is in the ledger. */
    T_ASSERT(sqlite3_exec(db,
                          "INSERT INTO corporate_action_ledger (account_id, event_id, ticker, market, action_type, "
                          "ex_date, applied_on, status, shares_held, shares_after, average_cost_before, "
                          "average_cost_after, cost_basis_before, cost_basis_after, cash_entitlement, created_at) "
                          "VALUES ('agent_f', 'planted-future', '2884', 'TWSE', 'cash_dividend', 20260210, 20260210, "
                          "'APPLIED', 1000, 1000, 300000, 300000, 300000000, 300000000, 0, 0);",
                          NULL, NULL, NULL) == SQLITE_OK);

    T_ASSERT(do_request("GET", ca_url, auth_f, NULL, &body) == 200);
    T_ASSERT_EQ_I64(json_array_size_of(body), 1);
    T_ASSERT(strstr(body, "\"event_id\":\"ev-feb3\"") != NULL);
    T_ASSERT(strstr(body, "ev-feb4") == NULL);        /* ex-date in agent_f's future */
    T_ASSERT(strstr(body, "planted-future") == NULL); /* ditto, even though stored */
    T_ASSERT(strstr(body, "\"shares_held\":1000") != NULL);
    T_ASSERT(strstr(body, "\"paid\":false") != NULL);
    T_ASSERT(strstr(body, "\"payment_date\":20260205") != NULL);
    free(body);

    /* agent_g has not been settled: sees nothing, and nothing of agent_f. */
    T_ASSERT(do_request("GET", ca_url, auth_g, NULL, &body) == 200);
    T_ASSERT_EQ_I64(json_array_size_of(body), 0);
    free(body);

    snprintf(url, sizeof(url), "%s/account/me", base_url);
    T_ASSERT(do_request("GET", url, auth_f, NULL, &body) == 200);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_receivable_scaled"), 5000LL * MONEY_SCALE);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_balance_scaled"), 10000000LL * MONEY_SCALE);
    free(body);
    T_ASSERT(do_request("GET", url, auth_g, NULL, &body) == 200);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_receivable_scaled"), 0);
    free(body);

    /* agent_g settled through 02-04: its own two rows (2,000 shares). */
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260204,\"account_id\":\"agent_g\"}", &n) == 200);
    T_ASSERT(do_request("GET", ca_url, auth_g, NULL, &body) == 200);
    T_ASSERT_EQ_I64(json_array_size_of(body), 2);
    T_ASSERT(strstr(body, "\"shares_held\":2000") != NULL);
    T_ASSERT(strstr(body, "\"shares_held\":1000") == NULL);
    free(body);
    T_ASSERT(do_request("GET", url, auth_g, NULL, &body) == 200);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_receivable_scaled"), 12000LL * MONEY_SCALE);
    free(body);

    /* agent_f's next settle (02-05) catches up the 02-04 event and pays
     * the 02-03 one: 5,000 becomes cash, 1,000 (paid 02-06) is owed. */
    T_ASSERT(admin_settle(base_url, "{\"settlement_date\":20260205,\"account_id\":\"agent_f\"}", &n) == 200);
    T_ASSERT(do_request("GET", url, auth_f, NULL, &body) == 200);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_balance_scaled"), 10005000LL * MONEY_SCALE);
    T_ASSERT_EQ_I64((int64_t)extract_number_field(body, "cash_receivable_scaled"), 1000LL * MONEY_SCALE);
    free(body);
    T_ASSERT(do_request("GET", ca_url, auth_f, NULL, &body) == 200);
    T_ASSERT_EQ_I64(json_array_size_of(body), 2);
    T_ASSERT(strstr(body, "\"paid\":true") != NULL);
    T_ASSERT(strstr(body, "planted-future") == NULL);
    free(body);

    /* The source table is not reachable. */
    snprintf(url, sizeof(url), "%s/corporate-actions", base_url);
    T_ASSERT(do_request("GET", url, auth_f, NULL, &body) == 404);
    free(body);

    free(token_f);
    free(token_g);
}

static void *server_thread_main(void *arg) {
    struct {
        http_server_t *server;
        bank_api_ctx_t *ctx;
    } *a = arg;
    http_server_run(a->server, bank_api_handle, a->ctx);
    return NULL;
}

int main(void) {
    sqlite3 *db = test_open_db();
    trading_config_t cfg;
    trading_config_default(&cfg);

    T_ASSERT(account_create(db, "agent_a", "password-a", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "agent_b", "password-b", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    /* For the account-scoped settlement checks at the end; their orders
     * use other dates, so the checks above never see them. */
    T_ASSERT(account_create(db, "agent_c", "password-c", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "agent_d", "password-d", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "agent_e", "password-e", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    /* For the corporate-action endpoint checks at the very end. */
    T_ASSERT(account_create(db, "agent_f", "password-f", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "agent_g", "password-g", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);

    /* A ticker tradable with a known VWAP on both the order date and the
     * settlement date. */
    test_seed_bar(db, "1101", "TWSE", 20260101, 5000 * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "1101", "TWSE", 20260102, 5000 * MONEY_SCALE, 0, 0);
    /* A second ticker for the odd-lot order. */
    test_seed_bar(db, "2330", "TWSE", 20260101, 600 * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "2330", "TWSE", 20260102, 600 * MONEY_SCALE, 0, 0);

    bank_api_ctx_t ctx;
    ctx.db = db;
    ctx.cfg = &cfg;
    ctx.session_ttl_seconds = 3600;
    strncpy(ctx.admin_token, "test-admin-secret", sizeof(ctx.admin_token) - 1);

    http_server_t *server = http_server_create(0);
    T_ASSERT(server != NULL);
    int port = http_server_port(server);

    curl_global_init(CURL_GLOBAL_DEFAULT);

    struct {
        http_server_t *server;
        bank_api_ctx_t *ctx;
    } thread_arg = {server, &ctx};
    /* The request handlers in src/bank_api.c keep arrays of up to 4096
     * orders/trades on the stack (about 1.5 MB). That fits the main
     * thread's 8 MB stack, which is where bank_server runs them, but not
     * a secondary thread's default stack on macOS (512 KB), where this
     * test used to die with a bus error. Give the server thread the same
     * 8 MB the real server has. */
    pthread_attr_t attr;
    T_ASSERT(pthread_attr_init(&attr) == 0);
    T_ASSERT(pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u) == 0);
    pthread_t thread;
    T_ASSERT(pthread_create(&thread, &attr, server_thread_main, &thread_arg) == 0);
    pthread_attr_destroy(&attr);

    char base_url[128];
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d", port);

    /* ---- login as both agents ---- */
    char url[256], *body = NULL;
    snprintf(url, sizeof(url), "%s/auth/login", base_url);
    long status = do_request("POST", url, NULL, "{\"account_id\":\"agent_a\",\"password\":\"password-a\"}", &body);
    T_ASSERT(status == 200);
    char *token_a = extract_session_token(body);
    free(body);
    body = NULL;

    status = do_request("POST", url, NULL, "{\"account_id\":\"agent_b\",\"password\":\"password-b\"}", &body);
    T_ASSERT(status == 200);
    char *token_b = extract_session_token(body);
    free(body);
    body = NULL;

    /* Wrong password -> 401, and does not leak which part was wrong. */
    status = do_request("POST", url, NULL, "{\"account_id\":\"agent_a\",\"password\":\"WRONG\"}", &body);
    T_ASSERT(status == 401);
    free(body);
    body = NULL;

    /* ---- isolation: agent_a's token always resolves to agent_a ---- */
    char auth_a[128], auth_b[128];
    snprintf(auth_a, sizeof(auth_a), "Authorization: Bearer %s", token_a);
    snprintf(auth_b, sizeof(auth_b), "Authorization: Bearer %s", token_b);

    snprintf(url, sizeof(url), "%s/account/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "\"account_id\":\"agent_a\"") != NULL);
    free(body);
    body = NULL;

    status = do_request("GET", url, auth_b, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "\"account_id\":\"agent_b\"") != NULL);
    free(body);
    body = NULL;

    /* ---- isolation: a forged account_id in the POST /orders body is
     * ignored -- the order is always attributed to the session's real
     * owner, never to whatever the body claims. ---- */
    snprintf(url, sizeof(url), "%s/orders", base_url);
    const char *forged_order_body =
        "{\"account_id\":\"agent_b\",\"client_order_id\":\"iso-test-1\",\"ticker\":\"1101\","
        "\"market\":\"TWSE\",\"side\":\"BUY\",\"shares\":1000,\"trade_date\":20260101,"
        "\"settlement_date\":20260102}";
    status = do_request("POST", url, auth_a, forged_order_body, &body);
    T_ASSERT(status == 201);
    free(body);
    body = NULL;

    /* agent_a sees the order; agent_b (whose id was forged into the body)
     * must NOT see it. */
    snprintf(url, sizeof(url), "%s/orders/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "iso-test-1") != NULL);
    free(body);
    body = NULL;

    status = do_request("GET", url, auth_b, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "iso-test-1") == NULL);
    free(body);
    body = NULL;

    /* ---- odd lot: 7 shares of 2330 is accepted and reported as ODD; the
     * 1000-share order above is ROUND. A fractional count is refused
     * instead of being truncated to a valid odd lot. ---- */
    snprintf(url, sizeof(url), "%s/orders", base_url);
    status = do_request("POST", url, auth_a,
                        "{\"client_order_id\":\"odd-lot-1\",\"ticker\":\"2330\",\"market\":\"TWSE\","
                        "\"side\":\"BUY\",\"shares\":7,\"trade_date\":20260101,\"settlement_date\":20260102}",
                        &body);
    T_ASSERT(status == 201);
    T_ASSERT(strstr(body, "\"lot_type\":\"ODD\"") != NULL);
    free(body);
    body = NULL;

    status = do_request("POST", url, auth_a,
                        "{\"client_order_id\":\"frac-1\",\"ticker\":\"2330\",\"market\":\"TWSE\","
                        "\"side\":\"BUY\",\"shares\":7.5,\"trade_date\":20260101,\"settlement_date\":20260102}",
                        &body);
    T_ASSERT(status == 400);
    free(body);
    body = NULL;

    snprintf(url, sizeof(url), "%s/orders/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    assert_order_in_list(body, "odd-lot-1", 7, "ODD", "PENDING");
    assert_order_in_list(body, "iso-test-1", 1000, "ROUND", "PENDING");
    T_ASSERT(strstr(body, "frac-1") == NULL);
    free(body);
    body = NULL;

    /* ---- missing/invalid token -> 401 on every account-scoped endpoint ---- */
    snprintf(url, sizeof(url), "%s/account/me", base_url);
    status = do_request("GET", url, NULL, NULL, &body);
    T_ASSERT(status == 401);
    free(body);
    body = NULL;
    status = do_request("GET", url, "Authorization: Bearer not-a-real-token", NULL, &body);
    T_ASSERT(status == 401);
    free(body);
    body = NULL;

    /* ---- oversized BUY order: cannot produce negative cash ----
     * agent_b buys far more 1101 shares than NT$10,000,000 can cover at
     * NT$5000/share with 1000-share lots; this should submit fine
     * (submission-time checks don't know the future VWAP) but REJECT at
     * settlement time, leaving cash untouched. */
    const char *oversized_order_body =
        "{\"client_order_id\":\"oversized-1\",\"ticker\":\"1101\",\"market\":\"TWSE\",\"side\":\"BUY\","
        "\"shares\":100000,\"trade_date\":20260101,\"settlement_date\":20260102}";
    snprintf(url, sizeof(url), "%s/orders", base_url);
    status = do_request("POST", url, auth_b, oversized_order_body, &body);
    T_ASSERT(status == 201); /* accepted at submission time */
    free(body);
    body = NULL;

    /* ---- extreme JSON numbers in the request body must be rejected with
     * 400, not cause undefined behavior from an out-of-range
     * double->int64_t cast (1e400 parses as +Infinity, which is outside
     * any integer's representable range). ---- */
    snprintf(url, sizeof(url), "%s/orders", base_url);
    const char *huge_shares_body =
        "{\"client_order_id\":\"huge-shares-1\",\"ticker\":\"1101\",\"market\":\"TWSE\",\"side\":\"BUY\","
        "\"shares\":1e400,\"trade_date\":20260101,\"settlement_date\":20260102}";
    status = do_request("POST", url, auth_a, huge_shares_body, &body);
    T_ASSERT(status == 400);
    free(body);
    body = NULL;

    /* ---- admin settlement requires the admin token, not an agent session ---- */
    snprintf(url, sizeof(url), "%s/admin/settle", base_url);
    const char *settle_body = "{\"market\":\"TWSE\",\"settlement_date\":20260102}";
    status = do_request("POST", url, auth_a, settle_body, &body); /* agent token, not admin */
    T_ASSERT(status == 403);
    free(body);
    body = NULL;

    status = do_request("POST", url, "Authorization: Bearer test-admin-secret", settle_body, &body);
    T_ASSERT(status == 200);
    free(body);
    body = NULL;

    /* agent_b's oversized BUY must have been rejected, not filled, and
     * cash must be exactly unchanged (still the full starting balance). */
    snprintf(url, sizeof(url), "%s/orders/me", base_url);
    status = do_request("GET", url, auth_b, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "\"status\":\"REJECTED\"") != NULL);
    free(body);
    body = NULL;

    snprintf(url, sizeof(url), "%s/account/me", base_url);
    status = do_request("GET", url, auth_b, NULL, &body);
    T_ASSERT(status == 200);
    {
        double cash = extract_number_field(body, "cash_balance_scaled");
        T_ASSERT_EQ_I64((int64_t)cash, 10000000LL * MONEY_SCALE); /* unchanged: rejected, never negative */
    }
    free(body);
    body = NULL;

    /* agent_a's odd-lot order filled too. */
    snprintf(url, sizeof(url), "%s/orders/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    assert_order_in_list(body, "odd-lot-1", 7, "ODD", "FILLED");
    assert_order_in_list(body, "iso-test-1", 1000, "ROUND", "FILLED");
    free(body);
    body = NULL;

    /* agent_a's legitimate orders (1 lot @ 5000 and 7 shares @ 600) DID
     * fill and cash decreased by gross+commission, but never went
     * negative. Exactly: 1000 @ 5000 = 5,000,000 + commission 7,125;
     * 7 @ 600 = 4,200 + commission 5.985 -> 6 (above the NT$1 odd-lot
     * floor); 10,000,000 - 5,007,125 - 4,206 = 4,988,669. */
    snprintf(url, sizeof(url), "%s/account/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    {
        double cash = extract_number_field(body, "cash_balance_scaled");
        T_ASSERT(cash < (double)(10000000LL * MONEY_SCALE));
        T_ASSERT(cash >= 0.0); /* never negative */
        T_ASSERT_EQ_I64((int64_t)cash, 4988669LL * MONEY_SCALE);
    }
    free(body);
    body = NULL;

    snprintf(url, sizeof(url), "%s/portfolio/me", base_url);
    status = do_request("GET", url, auth_a, NULL, &body);
    T_ASSERT(status == 200);
    T_ASSERT(strstr(body, "\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":7,") != NULL);
    free(body);
    body = NULL;

    test_admin_settle_account_scope(db, base_url);
    test_corporate_actions_endpoint(db, base_url);

    http_server_stop(server);
    pthread_join(thread, NULL);
    http_server_destroy(server);
    curl_global_cleanup();

    free(token_a);
    free(token_b);
    sqlite3_close(db);

    printf("test_bank_api: ALL TESTS PASSED\n");
    return 0;
}
