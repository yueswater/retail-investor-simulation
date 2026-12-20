#ifndef AI_TRADING_LEDGER_H
#define AI_TRADING_LEDGER_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"
#include "config.h"
#include "order.h"

/*
 * Ledger module: the single place that atomically mutates
 * cash/positions/average_cost/realized_pnl/trades/order_status for one
 * order fill.
 *
 * Every call wraps its work in `BEGIN IMMEDIATE ... COMMIT/ROLLBACK`, so:
 *   - cash, positions and the order's status always move together or not
 *     at all (no partial updates, even on crash -- SQLite's rollback
 *     journal / WAL guarantees the whole transaction is atomic).
 *   - the authoritative cash/shares sufficiency check happens AFTER
 *     acquiring the write lock and re-reading the current row, so it can
 *     never be stale, regardless of how many orders are processed in
 *     sequence or what order the broker calls this in.
 *   - trades.order_id is UNIQUE, and this function first checks that the
 *     order's status is still PENDING before doing anything; if a crash
 *     happened after a previous COMMIT, the order would already be
 *     FILLED/REJECTED and this call becomes a safe no-op
 *     (LEDGER_ALREADY_PROCESSED). If a crash happened mid-transaction
 *     (before COMMIT), SQLite rolled it back entirely, so the order is
 *     still PENDING and the retry proceeds normally. Either way, a trade
 *     is never double-booked and cash is never double-charged.
 */

typedef struct {
    int64_t trade_id;
    int64_t order_id;
    char account_id[ACCOUNT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    order_side_t side;
    int64_t shares;
    int64_t execution_price_scaled;
    int64_t gross_amount_scaled;
    int64_t commission_scaled;
    int64_t tax_scaled;
    int64_t net_cash_delta_scaled;     /* signed: negative for BUY, positive for SELL */
    int64_t realized_pnl_delta_scaled; /* non-zero only for SELL */
    int64_t settlement_date;
    int64_t executed_at;
} trade_t;

typedef enum {
    LEDGER_FILLED,            /* trade booked, order marked FILLED */
    LEDGER_REJECTED,          /* fill-time check failed; order marked REJECTED, no trade booked */
    LEDGER_ALREADY_PROCESSED, /* order was no longer PENDING; safe no-op (crash-recovery path) */
    LEDGER_ERR_NOT_FOUND,     /* order_id does not exist */
    LEDGER_ERR_DB
} ledger_fill_outcome_t;

/* Attempts to fill order_id at execution_price_scaled (the caller --
 * broker.c -- is responsible for having obtained this from
 * market_get_vwap() for the order's settlement_date and for calling this
 * function in the fixed deterministic order: all SELL orders before all
 * BUY orders, ordered by order_id). On LEDGER_FILLED, *out_trade is filled
 * in. On LEDGER_REJECTED, *out_reject_reason explains why (insufficient
 * cash or insufficient shares) and the order's `orders.reject_reason`
 * column is updated accordingly; the account/position are left untouched.
 */
ledger_fill_outcome_t ledger_execute_fill(sqlite3 *db, const trading_config_t *cfg, int64_t order_id,
                                           int64_t execution_price_scaled, trade_t *out_trade,
                                           order_validation_result_t *out_reject_reason);

/* Marks a PENDING order as UNFILLED_NO_VWAP (used by broker.c when no
 * valid VWAP exists for the settlement date). This still goes through a
 * short transaction and is itself idempotent (no-op if already decided). */
ledger_fill_outcome_t ledger_mark_unfilled_no_vwap(sqlite3 *db, int64_t order_id);

/* Phase 5 addition (purely additive read-side helper for the HTTP API's
 * GET /trades/me -- does not change any existing ledger.c fill logic).
 * Fills out_trades (capacity max_trades) with every trade belonging to
 * account_id, most recent first (trade_id DESC). *num_out receives the
 * count. Returns true on success, false on a genuine DB error. Isolation
 * note: the caller MUST have resolved account_id from a verified session
 * token, never from a caller-claimed value. */
bool ledger_list_trades_by_account(sqlite3 *db, const char *account_id, trade_t *out_trades,
                                    int max_trades, int *num_out);

#endif /* AI_TRADING_LEDGER_H */
