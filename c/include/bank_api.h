/*
 * bank_api.h
 *
 * HTTP-facing business logic for the bank service (Phase 5, spec section
 * 6.2). This module is the ONLY place that translates an http_request_t
 * into a call against bankcore (account/auth/portfolio/order/broker) and
 * back into an http_response_t. It never trusts a caller-supplied
 * account_id; every account-mutating or account-scoped read ALWAYS
 * resolves the acting account_id via auth_verify_session() from the
 * Authorization header, exactly as auth.h requires.
 *
 * Endpoints implemented (spec 6.2):
 *   POST /auth/login     {"account_id","password"} -> {"session_token",...}
 *   GET  /account/me      Authorization: Bearer <token> -> account summary
 *   GET  /portfolio/me    Authorization: Bearer <token> -> positions[]
 *   GET  /trades/me       Authorization: Bearer <token> -> trades[]
 *   GET  /orders/me       Authorization: Bearer <token> -> orders[]
 *   GET  /corporate-actions/me
 *                         Authorization: Bearer <token> -> this account's
 *                         corporate-action ledger[] (dividends, stock
 *                         dividends, capital reductions, conversions it was
 *                         entitled to): event_id, ticker, market,
 *                         action_type, ex_date, shares_held,
 *                         cash_entitlement_scaled, amount_is_indicative,
 *                         payment_date (null if unknown), paid,
 *                         cash_credited_scaled, cash_receivable_scaled,
 *                         shares_after, shares_change, new_ticker,
 *                         new_market, new_shares,
 *                         fractional_shares_dropped_e12, average cost
 *                         before/after, status, needs_review, note. Never
 *                         an event whose ex_date is after the date this
 *                         account has been settled through; never the
 *                         corporate_actions table itself.
 *   GET /account/me also carries cash_receivable_scaled: entitled cash not
 *   paid yet (not part of cash_balance_scaled or total_equity_scaled).
 *   POST /orders          Authorization: Bearer <token>, body describes one
 *                          order -> submitted order or rejection
 *
 * Plus one deliberate extension beyond the spec's 6 agent-facing endpoints:
 *   POST /admin/settle    Authorization: Bearer <ADMIN_TOKEN>, body
 *                          {"settlement_date": YYYYMMDD,
 *                           "market": "TWSE" (optional),
 *                           "account_id": "<agent>" (optional)}
 *                          -> triggers broker_run_settlement() for that
 *                          settlement_date, optionally limited to one
 *                          market and/or one account. That also applies
 *                          the corporate actions due for the same
 *                          accounts before any order is filled.
 *                          account_id absent or "" settles every account;
 *                          a string settles only that account (an id that
 *                          matches no account settles nothing and is not
 *                          an error); any other JSON type, or a string of
 *                          ACCOUNT_ID_MAXLEN bytes or more, is a 400.
 *                          backtest_runner always sends its own agent id,
 *                          so runners going through the days in parallel
 *                          never settle each other's orders: another
 *                          runner's settle can no longer split one agent's
 *                          SELLs and BUYs for a date into separate passes.
 *                          200 -> {"num_results", "results": [...]}.
 *                          If more orders match than one call can hold
 *                          (4096), nothing is settled and the reply is a
 *                          500 with {"error", "num_pending", "max_results"};
 *                          it is never a 200 with part of the orders left
 *                          PENDING.
 * This is NOT an agent-facing endpoint -- the spec's broker/ledger design
 * requires *something* outside the agent process to decide when "T+1 has
 * arrived" and trigger settlement (src/broker.c's comment: "Call
 * broker_run_settlement() once per settlement_date"). Since bank_server and
 * the agent must be different processes (spec section 0) and agents must
 * never be able to directly influence settlement timing, this hook is
 * gated by a separate shared-secret header that is never issued to, or
 * derivable from, any agent session token -- see bank_api_handle()'s
 * ADMIN_TOKEN check. Only the backtest orchestrator (apps/backtest_runner.c),
 * which plays the role of "the exchange's clock", is expected to call it.
 */
#ifndef AI_TRADING_BANK_API_H
#define AI_TRADING_BANK_API_H

#include <sqlite3.h>

#include "config.h"
#include "http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    sqlite3 *db;
    const trading_config_t *cfg;
    char admin_token[128]; /* shared secret for POST /admin/settle; "" disables the endpoint entirely */
    int64_t session_ttl_seconds;
} bank_api_ctx_t;

/* The http_handler_fn_t to pass to http_server_run(); user_data must point
 * at a bank_api_ctx_t. Routes by (method, path) to the handlers below. */
void bank_api_handle(const http_request_t *req, http_response_t *resp, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_BANK_API_H */
