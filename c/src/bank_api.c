#include "bank_api.h"

#include <cjson/cJSON.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "account.h"
#include "auth.h"
#include "broker.h"
#include "corporate_actions.h"
#include "ledger.h"
#include "market.h"
#include "money.h"
#include "order.h"
#include "portfolio.h"

/* ---- small helpers -------------------------------------------------------- */

/* cJSON stores every number as a double. Casting an out-of-range or
 * non-finite double (NaN/Inf, or anything a client could produce with a
 * literal like 1e400) directly to int64_t is undefined behavior in C.
 * This rejects anything outside the range a double can represent exactly
 * (+/-2^53) BEFORE casting -- comfortably enough for this project's real
 * values (share counts, YYYYMMDD dates), and the cast below is then always
 * well-defined. Returns 0 (rejected) if `node` is not a number at all. */
static int json_number_to_i64(const cJSON *node, int64_t *out) {
    if (!cJSON_IsNumber(node)) return 0;
    double v = node->valuedouble;
    if (!isfinite(v)) return 0;
    if (v < -9007199254740992.0 || v > 9007199254740992.0) return 0; /* beyond +/-2^53 */
    *out = (int64_t)v;
    return 1;
}

/* Constant-time-ish string equality for the admin token comparison. Not a
 * hardened implementation (this is a loopback-only research tool, not an
 * internet-facing service), but it avoids the most obvious early-exit
 * length/prefix timing signal that a naive strcmp() gives a local
 * attacker. */
static int constant_time_streq(const char *a, const char *b) {
    size_t len_a = strlen(a), len_b = strlen(b);
    if (len_a != len_b) return 0;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < len_a; i++) diff = (unsigned char)(diff | (unsigned char)(a[i] ^ b[i]));
    return diff == 0;
}

static void respond_error(http_response_t *resp, int status, const char *message) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    char *text = cJSON_PrintUnformatted(root);
    http_response_set_json(resp, status, text);
    free(text);
    cJSON_Delete(root);
}

/* Pulls the bearer token out of an Authorization header value. Accepts
 * both "Bearer <token>" (preferred) and a bare token (fallback, for
 * simplicity of hand-written test clients). Writes "" if req->authorization
 * is empty. */
static void extract_bearer_token(const char *authorization, char *out, size_t out_size) {
    out[0] = '\0';
    if (!authorization || authorization[0] == '\0') return;
    const char *token = authorization;
    if (strncasecmp(authorization, "Bearer ", 7) == 0) {
        token = authorization + 7;
        while (*token == ' ') token++;
    }
    strncpy(out, token, out_size - 1);
    out[out_size - 1] = '\0';
}

/* Resolves the caller's account_id from the request's Authorization
 * header. Returns 1 on success (out_account_id filled), 0 on failure (resp
 * is populated with a 401 and the caller must return immediately without
 * touching the database any further). This is THE isolation boundary: no
 * handler below this point ever reads an account_id from the request body. */
static int require_session(sqlite3 *db, const http_request_t *req, char *out_account_id,
                            size_t out_account_id_size, http_response_t *resp) {
    char token[HTTP_AUTH_HEADER_MAXLEN];
    extract_bearer_token(req->authorization, token, sizeof(token));
    if (token[0] == '\0') {
        respond_error(resp, 401, "missing Authorization header");
        return 0;
    }
    auth_result_t rc = auth_verify_session(db, token, out_account_id, out_account_id_size);
    if (rc == AUTH_ERR_SESSION_EXPIRED) {
        respond_error(resp, 401, "session expired");
        return 0;
    }
    if (rc != AUTH_OK) {
        respond_error(resp, 401, "invalid session token");
        return 0;
    }
    return 1;
}

static const char *order_side_str(order_side_t side) { return side == ORDER_SIDE_BUY ? "BUY" : "SELL"; }

static const char *order_status_str(order_status_t status) {
    switch (status) {
        case ORDER_STATUS_PENDING: return "PENDING";
        case ORDER_STATUS_FILLED: return "FILLED";
        case ORDER_STATUS_REJECTED: return "REJECTED";
        case ORDER_STATUS_UNFILLED_NO_VWAP: return "UNFILLED_NO_VWAP";
        default: return "CANCELLED";
    }
}

static const char *order_validation_error_str(order_validation_result_t rc) {
    switch (rc) {
        case ORDER_OK: return "OK";
        case ORDER_ERR_ACCOUNT_NOT_FOUND: return "ACCOUNT_NOT_FOUND";
        case ORDER_ERR_ACCOUNT_INACTIVE: return "ACCOUNT_INACTIVE";
        case ORDER_ERR_ACCOUNT_NOT_VERIFIED: return "ACCOUNT_NOT_VERIFIED";
        case ORDER_ERR_TICKER_NOT_TRADABLE: return "TICKER_NOT_TRADABLE";
        case ORDER_ERR_INVALID_SHARES: return "INVALID_SHARES";
        case ORDER_ERR_ODD_LOT_UNSUPPORTED: return "ODD_LOT_UNSUPPORTED";
        case ORDER_ERR_INSUFFICIENT_CASH: return "INSUFFICIENT_CASH";
        case ORDER_ERR_INSUFFICIENT_SHARES: return "INSUFFICIENT_SHARES";
        case ORDER_ERR_DUPLICATE_ORDER: return "DUPLICATE_ORDER";
        case ORDER_ERR_WASH_TRADE_SAME_DAY: return "WASH_TRADE_SAME_DAY";
        case ORDER_ERR_NO_VWAP: return "NO_VWAP";
        case ORDER_ERR_DB: return "DB_ERROR";
        default: return "INVALID_ARGUMENT";
    }
}

static int http_status_for_order_error(order_validation_result_t rc) {
    switch (rc) {
        case ORDER_OK: return 201;
        case ORDER_ERR_ACCOUNT_NOT_FOUND:
        case ORDER_ERR_ACCOUNT_INACTIVE:
        case ORDER_ERR_ACCOUNT_NOT_VERIFIED: return 403;
        case ORDER_ERR_TICKER_NOT_TRADABLE:
        case ORDER_ERR_INVALID_SHARES:
        case ORDER_ERR_ODD_LOT_UNSUPPORTED:
        case ORDER_ERR_INVALID_ARGUMENT: return 400;
        case ORDER_ERR_DUPLICATE_ORDER:
        case ORDER_ERR_WASH_TRADE_SAME_DAY:
        case ORDER_ERR_INSUFFICIENT_CASH:
        case ORDER_ERR_INSUFFICIENT_SHARES: return 409;
        default: return 500;
    }
}

static cJSON *order_to_json(const order_t *o) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "order_id", (double)o->order_id);
    cJSON_AddStringToObject(j, "client_order_id", o->client_order_id);
    cJSON_AddStringToObject(j, "ticker", o->ticker);
    cJSON_AddStringToObject(j, "market", o->market);
    cJSON_AddStringToObject(j, "side", order_side_str(o->side));
    cJSON_AddStringToObject(j, "lot_type", o->lot_type == ORDER_LOT_ROUND ? "ROUND" : "ODD");
    cJSON_AddNumberToObject(j, "shares", (double)o->shares);
    cJSON_AddNumberToObject(j, "trade_date", (double)o->trade_date);
    cJSON_AddNumberToObject(j, "settlement_date", (double)o->settlement_date);
    cJSON_AddStringToObject(j, "status", order_status_str(o->status));
    cJSON_AddStringToObject(j, "reject_reason", o->reject_reason[0] ? o->reject_reason : "");
    return j;
}

static cJSON *trade_to_json(const trade_t *t) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "trade_id", (double)t->trade_id);
    cJSON_AddNumberToObject(j, "order_id", (double)t->order_id);
    cJSON_AddStringToObject(j, "ticker", t->ticker);
    cJSON_AddStringToObject(j, "market", t->market);
    cJSON_AddStringToObject(j, "side", order_side_str(t->side));
    cJSON_AddNumberToObject(j, "shares", (double)t->shares);
    cJSON_AddNumberToObject(j, "execution_price_scaled", (double)t->execution_price_scaled);
    cJSON_AddNumberToObject(j, "gross_amount_scaled", (double)t->gross_amount_scaled);
    cJSON_AddNumberToObject(j, "commission_scaled", (double)t->commission_scaled);
    cJSON_AddNumberToObject(j, "tax_scaled", (double)t->tax_scaled);
    cJSON_AddNumberToObject(j, "net_cash_delta_scaled", (double)t->net_cash_delta_scaled);
    cJSON_AddNumberToObject(j, "realized_pnl_delta_scaled", (double)t->realized_pnl_delta_scaled);
    cJSON_AddNumberToObject(j, "settlement_date", (double)t->settlement_date);
    return j;
}

static cJSON *position_to_json(const position_t *p) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "ticker", p->ticker);
    cJSON_AddStringToObject(j, "market", p->market);
    cJSON_AddNumberToObject(j, "shares", (double)p->shares);
    cJSON_AddNumberToObject(j, "average_cost_scaled", (double)p->average_cost_scaled);
    return j;
}

/* ---- endpoint handlers ----------------------------------------------------- */

static void handle_login(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    cJSON *body = cJSON_Parse(req->body);
    if (!body) {
        respond_error(resp, 400, "invalid JSON body");
        return;
    }
    cJSON *account_id_j = cJSON_GetObjectItemCaseSensitive(body, "account_id");
    cJSON *password_j = cJSON_GetObjectItemCaseSensitive(body, "password");
    if (!cJSON_IsString(account_id_j) || !cJSON_IsString(password_j)) {
        cJSON_Delete(body);
        respond_error(resp, 400, "account_id and password (strings) are required");
        return;
    }

    auth_session_t session;
    auth_result_t rc = auth_login(ctx->db, account_id_j->valuestring, password_j->valuestring,
                                   ctx->session_ttl_seconds, &session);
    cJSON_Delete(body);

    if (rc == AUTH_ERR_NOT_FOUND || rc == AUTH_ERR_WRONG_PASSWORD) {
        /* Deliberately the same message/status for both cases, so the API
         * never leaks whether a given account_id exists. */
        respond_error(resp, 401, "invalid account_id or password");
        return;
    }
    if (rc == AUTH_ERR_ACCOUNT_INACTIVE) {
        respond_error(resp, 403, "account is inactive");
        return;
    }
    if (rc != AUTH_OK) {
        respond_error(resp, 500, "login failed");
        return;
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "account_id", session.account_id);
    cJSON_AddStringToObject(out, "session_token", session.session_token);
    cJSON_AddNumberToObject(out, "expires_at", (double)session.expires_at);
    char *text = cJSON_PrintUnformatted(out);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(out);
}

static void handle_account_me(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    account_summary_t summary;
    if (account_get_summary(ctx->db, account_id, 0, &summary) != ACCOUNT_OK) {
        respond_error(resp, 500, "failed to load account summary");
        return;
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "account_id", summary.account_id);
    cJSON_AddNumberToObject(out, "cash_balance_scaled", (double)summary.cash_balance_scaled);
    cJSON_AddNumberToObject(out, "available_cash_scaled", (double)summary.available_cash_scaled);
    cJSON_AddNumberToObject(out, "holdings_market_value_scaled", (double)summary.holdings_market_value_scaled);
    cJSON_AddNumberToObject(out, "total_equity_scaled", (double)summary.total_equity_scaled);
    cJSON_AddNumberToObject(out, "realized_pnl_scaled", (double)summary.realized_pnl_scaled);
    cJSON_AddNumberToObject(out, "unrealized_pnl_scaled", (double)summary.unrealized_pnl_scaled);
    cJSON_AddNumberToObject(out, "cash_receivable_scaled", (double)summary.cash_receivable_scaled);
    char *text = cJSON_PrintUnformatted(out);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(out);
}

static void handle_portfolio_me(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    position_t positions[1024];
    int num = 0;
    if (portfolio_list_by_account(ctx->db, account_id, positions, 1024, &num) != PORTFOLIO_OK) {
        respond_error(resp, 500, "failed to load portfolio");
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) cJSON_AddItemToArray(arr, position_to_json(&positions[i]));
    char *text = cJSON_PrintUnformatted(arr);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(arr);
}

static void handle_trades_me(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    trade_t trades[4096];
    int num = 0;
    if (!ledger_list_trades_by_account(ctx->db, account_id, trades, 4096, &num)) {
        respond_error(resp, 500, "failed to load trades");
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) cJSON_AddItemToArray(arr, trade_to_json(&trades[i]));
    char *text = cJSON_PrintUnformatted(arr);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(arr);
}

static cJSON *corporate_action_to_json(const ca_ledger_entry_t *e) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "event_id", e->event_id);
    cJSON_AddStringToObject(j, "ticker", e->ticker);
    cJSON_AddStringToObject(j, "market", e->market);
    cJSON_AddStringToObject(j, "action_type", e->action_type);
    cJSON_AddNumberToObject(j, "ex_date", (double)e->ex_date);
    cJSON_AddNumberToObject(j, "shares_held", (double)e->shares_held);
    cJSON_AddNumberToObject(j, "cash_entitlement_scaled", (double)e->cash_entitlement_scaled);
    cJSON_AddBoolToObject(j, "amount_is_indicative", e->amount_is_indicative);
    if (e->payment_date > 0) {
        cJSON_AddNumberToObject(j, "payment_date", (double)e->payment_date);
    } else {
        cJSON_AddNullToObject(j, "payment_date");
    }
    cJSON_AddBoolToObject(j, "paid", e->paid_on > 0);
    cJSON_AddNumberToObject(j, "cash_credited_scaled", (double)e->cash_credited_scaled);
    int64_t receivable = e->paid_on > 0 ? 0 : e->cash_entitlement_scaled - e->cash_credited_scaled;
    cJSON_AddNumberToObject(j, "cash_receivable_scaled", (double)(receivable > 0 ? receivable : 0));
    cJSON_AddNumberToObject(j, "shares_after", (double)e->shares_after);
    cJSON_AddNumberToObject(j, "shares_change", (double)(e->shares_after - e->shares_held));
    if (e->new_ticker[0] != '\0') {
        cJSON_AddStringToObject(j, "new_ticker", e->new_ticker);
        cJSON_AddStringToObject(j, "new_market", e->new_market);
    } else {
        cJSON_AddNullToObject(j, "new_ticker");
        cJSON_AddNullToObject(j, "new_market");
    }
    cJSON_AddNumberToObject(j, "new_shares", (double)e->new_shares);
    cJSON_AddNumberToObject(j, "fractional_shares_dropped_e12", (double)e->fractional_shares_dropped_e12);
    cJSON_AddNumberToObject(j, "average_cost_before_scaled", (double)e->average_cost_before_scaled);
    cJSON_AddNumberToObject(j, "average_cost_after_scaled", (double)e->average_cost_after_scaled);
    cJSON_AddStringToObject(j, "status", e->status);
    cJSON_AddBoolToObject(j, "needs_review", e->needs_review);
    cJSON_AddStringToObject(j, "note", e->note);
    return j;
}

/* GET /corporate-actions/me: this account's own corporate-action ledger,
 * agent-safe view only (corporate_actions_list_for_agent(): no event with
 * an ex-date after the date this account has been settled through, and
 * the indicative cash amount while the final one was not yet public).
 * The corporate_actions table itself is never exposed. */
static void handle_corporate_actions_me(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    enum { MAX_ROWS = 4096 }; /* the data has 1,746 events; at most one row each */
    ca_ledger_entry_t *rows = (ca_ledger_entry_t *)malloc(sizeof(ca_ledger_entry_t) * MAX_ROWS);
    if (!rows) {
        respond_error(resp, 500, "out of memory");
        return;
    }
    int num = 0;
    if (!corporate_actions_list_for_agent(ctx->db, account_id, rows, MAX_ROWS, &num)) {
        free(rows);
        respond_error(resp, 500, "failed to load corporate actions");
        return;
    }
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) cJSON_AddItemToArray(arr, corporate_action_to_json(&rows[i]));
    free(rows);
    char *text = cJSON_PrintUnformatted(arr);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(arr);
}

static void handle_orders_me(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    order_t orders[4096];
    int num = 0;
    if (order_list_by_account(ctx->db, account_id, orders, 4096, &num) != ORDER_OK) {
        respond_error(resp, 500, "failed to load orders");
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) cJSON_AddItemToArray(arr, order_to_json(&orders[i]));
    char *text = cJSON_PrintUnformatted(arr);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(arr);
}

static void handle_post_orders(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char account_id[ACCOUNT_ID_MAXLEN];
    if (!require_session(ctx->db, req, account_id, sizeof(account_id), resp)) return;

    cJSON *body = cJSON_Parse(req->body);
    if (!body) {
        respond_error(resp, 400, "invalid JSON body");
        return;
    }
    cJSON *client_order_id_j = cJSON_GetObjectItemCaseSensitive(body, "client_order_id");
    cJSON *ticker_j = cJSON_GetObjectItemCaseSensitive(body, "ticker");
    cJSON *market_j = cJSON_GetObjectItemCaseSensitive(body, "market");
    cJSON *side_j = cJSON_GetObjectItemCaseSensitive(body, "side");
    cJSON *shares_j = cJSON_GetObjectItemCaseSensitive(body, "shares");
    cJSON *trade_date_j = cJSON_GetObjectItemCaseSensitive(body, "trade_date");
    cJSON *settlement_date_j = cJSON_GetObjectItemCaseSensitive(body, "settlement_date");

    /* Note: even if the body also contains an "account_id" field (an
     * agent lying about who it is), it is never read -- account_id above
     * came exclusively from require_session(). This is the isolation
     * guarantee spec section 11 tests for. */

    if (!cJSON_IsString(client_order_id_j) || !cJSON_IsString(ticker_j) || !cJSON_IsString(market_j) ||
        !cJSON_IsString(side_j)) {
        cJSON_Delete(body);
        respond_error(resp, 400, "client_order_id, ticker, market, side (strings) are required");
        return;
    }

    int64_t shares_i64, trade_date_i64, settlement_date_i64;
    if (!json_number_to_i64(shares_j, &shares_i64) || !json_number_to_i64(trade_date_j, &trade_date_i64) ||
        !json_number_to_i64(settlement_date_j, &settlement_date_i64)) {
        cJSON_Delete(body);
        respond_error(resp, 400, "shares, trade_date, settlement_date must be finite numbers within range");
        return;
    }
    /* json_number_to_i64() truncates toward zero. With odd lots open, a
     * fractional count such as 7.9 would otherwise become a valid 7-share
     * order, so require an exact integer. */
    if ((double)shares_i64 != shares_j->valuedouble) {
        cJSON_Delete(body);
        respond_error(resp, 400, "shares must be a whole number");
        return;
    }

    order_side_t side;
    if (strcmp(side_j->valuestring, "BUY") == 0) {
        side = ORDER_SIDE_BUY;
    } else if (strcmp(side_j->valuestring, "SELL") == 0) {
        side = ORDER_SIDE_SELL;
    } else {
        cJSON_Delete(body);
        respond_error(resp, 400, "side must be \"BUY\" or \"SELL\"");
        return;
    }

    order_t order;
    order_validation_result_t rc =
        order_submit(ctx->db, ctx->cfg, account_id, client_order_id_j->valuestring, ticker_j->valuestring,
                     market_j->valuestring, side, order_lot_type_for_shares(ctx->cfg, shares_i64),
                     shares_i64, trade_date_i64,
                     settlement_date_i64, &order);
    cJSON_Delete(body);

    if (rc != ORDER_OK) {
        respond_error(resp, http_status_for_order_error(rc), order_validation_error_str(rc));
        return;
    }

    cJSON *out = order_to_json(&order);
    char *text = cJSON_PrintUnformatted(out);
    http_response_set_json(resp, 201, text);
    free(text);
    cJSON_Delete(out);
}

static void handle_admin_settle(bank_api_ctx_t *ctx, const http_request_t *req, http_response_t *resp) {
    char token[HTTP_AUTH_HEADER_MAXLEN];
    extract_bearer_token(req->authorization, token, sizeof(token));
    /* Separate trust domain from agent sessions on purpose -- see
     * bank_api.h's top-of-file comment. If ADMIN_TOKEN was never
     * configured, this endpoint is unreachable by design. */
    if (ctx->admin_token[0] == '\0' || !constant_time_streq(token, ctx->admin_token)) {
        respond_error(resp, 403, "admin token required");
        return;
    }

    cJSON *body = cJSON_Parse(req->body);
    if (!body) {
        respond_error(resp, 400, "invalid JSON body");
        return;
    }
    cJSON *market_j = cJSON_GetObjectItemCaseSensitive(body, "market");
    cJSON *account_id_j = cJSON_GetObjectItemCaseSensitive(body, "account_id");
    cJSON *settlement_date_j = cJSON_GetObjectItemCaseSensitive(body, "settlement_date");
    int64_t settlement_date;
    if (!json_number_to_i64(settlement_date_j, &settlement_date)) {
        cJSON_Delete(body);
        respond_error(resp, 400, "settlement_date must be a finite number within range");
        return;
    }
    /* account_id is optional: absent or "" settles every account, a
     * string settles only that account. Anything else (a number, null,
     * an object) is a client bug, and guessing "all accounts" for it
     * would reintroduce the cross-runner race, so it is refused. */
    if (account_id_j != NULL && !cJSON_IsString(account_id_j)) {
        cJSON_Delete(body);
        respond_error(resp, 400, "account_id must be a string");
        return;
    }
    /* No account_id can be this long (ACCOUNT_ID_MAXLEN includes the NUL),
     * and truncating it could match a different, real account. */
    if (account_id_j != NULL && strlen(account_id_j->valuestring) >= ACCOUNT_ID_MAXLEN) {
        cJSON_Delete(body);
        respond_error(resp, 400, "account_id is too long");
        return;
    }
    /* Copy market and account_id into local buffers BEFORE deleting body --
     * their valuestrings are owned by the cJSON tree and would otherwise
     * dangle once body is freed. */
    char market_buf[MARKET_MAXLEN];
    const char *market = NULL;
    if (cJSON_IsString(market_j) && market_j->valuestring[0] != '\0') {
        strncpy(market_buf, market_j->valuestring, sizeof(market_buf) - 1);
        market_buf[sizeof(market_buf) - 1] = '\0';
        market = market_buf;
    }
    char account_id_buf[ACCOUNT_ID_MAXLEN];
    const char *account_id = NULL;
    if (account_id_j != NULL && account_id_j->valuestring[0] != '\0') {
        strncpy(account_id_buf, account_id_j->valuestring, sizeof(account_id_buf) - 1);
        account_id_buf[sizeof(account_id_buf) - 1] = '\0';
        account_id = account_id_buf;
    }
    cJSON_Delete(body);

    /* One account-scoped call holds one agent's orders for one day, far
     * below this limit. If a call ever matches more, broker_run_settlement
     * settles nothing and reports how many matched; that is passed on as
     * an error so the caller cannot mistake it for a completed run. */
    enum { MAX_SETTLE_RESULTS = 4096 };
    settlement_result_t results[MAX_SETTLE_RESULTS];
    int num_results = 0;
    broker_result_t brc = broker_run_settlement(ctx->db, ctx->cfg, market, account_id, settlement_date, results,
                                                MAX_SETTLE_RESULTS, &num_results);
    if (brc == BROKER_ERR_TOO_MANY_ORDERS) {
        cJSON *err = cJSON_CreateObject();
        cJSON_AddStringToObject(err, "error", "too many pending orders for one settlement call; nothing was settled");
        cJSON_AddNumberToObject(err, "num_pending", num_results);
        cJSON_AddNumberToObject(err, "max_results", MAX_SETTLE_RESULTS);
        char *err_text = cJSON_PrintUnformatted(err);
        http_response_set_json(resp, 500, err_text);
        free(err_text);
        cJSON_Delete(err);
        return;
    }
    if (brc != BROKER_OK) {
        respond_error(resp, 500, "settlement failed");
        return;
    }

    cJSON *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "num_results", num_results);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num_results; i++) {
        settlement_result_t *r = &results[i];
        cJSON *j = cJSON_CreateObject();
        cJSON_AddNumberToObject(j, "order_id", (double)r->order_id);
        cJSON_AddStringToObject(j, "ticker", r->ticker);
        cJSON_AddStringToObject(j, "market", r->market);
        cJSON_AddBoolToObject(j, "filled", r->filled);
        cJSON_AddBoolToObject(j, "rejected", r->rejected);
        cJSON_AddBoolToObject(j, "unfilled_no_vwap", r->unfilled_no_vwap);
        if (r->rejected) cJSON_AddStringToObject(j, "reject_reason", order_validation_error_str(r->reject_reason));
        cJSON_AddItemToArray(arr, j);
    }
    cJSON_AddItemToObject(out, "results", arr);
    char *text = cJSON_PrintUnformatted(out);
    http_response_set_json(resp, 200, text);
    free(text);
    cJSON_Delete(out);
}

/* ---- router ---------------------------------------------------------------- */

void bank_api_handle(const http_request_t *req, http_response_t *resp, void *user_data) {
    bank_api_ctx_t *ctx = (bank_api_ctx_t *)user_data;

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/auth/login") == 0) {
        handle_login(ctx, req, resp);
    } else if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/account/me") == 0) {
        handle_account_me(ctx, req, resp);
    } else if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/portfolio/me") == 0) {
        handle_portfolio_me(ctx, req, resp);
    } else if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/trades/me") == 0) {
        handle_trades_me(ctx, req, resp);
    } else if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/corporate-actions/me") == 0) {
        handle_corporate_actions_me(ctx, req, resp);
    } else if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/orders/me") == 0) {
        handle_orders_me(ctx, req, resp);
    } else if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/orders") == 0) {
        handle_post_orders(ctx, req, resp);
    } else if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/admin/settle") == 0) {
        handle_admin_settle(ctx, req, resp);
    } else {
        respond_error(resp, 404, "not found");
    }
}
