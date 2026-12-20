#ifndef AI_TRADING_BROKER_H
#define AI_TRADING_BROKER_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "config.h"
#include "ledger.h"
#include "order.h"

/*
 * Broker module: the settlement engine.
 *
 * Call broker_run_settlement() once per settlement_date (i.e. once T+1's
 * data is available) to process every still-PENDING order whose
 * settlement_date matches. Processing order is fixed and auditable:
 *   1. All SELL orders first, ordered by order_id ascending.
 *   2. Then all BUY orders, ordered by order_id ascending.
 * This is deterministic regardless of submission order or how many times
 * settlement is re-run (already-decided orders are simply skipped), and
 * selling before buying maximizes available cash before buy orders are
 * fill-checked, which matches the spec's requirement that sells be
 * processed before buys.
 *
 * For each order: look up VWAP(settlement_date) for its ticker/market. If
 * none exists, the order is marked UNFILLED_NO_VWAP (not counted as
 * executed, per spec) and left alone -- not retried automatically; the
 * caller may call broker_run_settlement() again on a later date if it
 * wants to keep trying, though a backtest driver would typically just
 * accept the no-fill and move on. Otherwise ledger_execute_fill() is
 * called, which re-validates cash/shares fresh and atomically updates
 * everything.
 */

typedef struct {
    int64_t order_id;
    order_side_t side;
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    bool filled;
    bool rejected;
    bool unfilled_no_vwap;
    order_validation_result_t reject_reason; /* valid only if rejected */
    trade_t trade;                           /* valid only if filled */
} settlement_result_t;

typedef enum {
    BROKER_OK = 0,
    BROKER_ERR_DB,
    BROKER_ERR_INVALID_ARGUMENT,
    /* More orders matched than one run can hold; nothing was settled. */
    BROKER_ERR_TOO_MANY_ORDERS
} broker_result_t;

/* Largest number of orders one broker_run_settlement() call can settle
 * per side (SELL or BUY); the per-side lists are kept on the stack. */
#define BROKER_MAX_ORDERS_PER_SIDE 4096

/* Processes every PENDING order with the given settlement_date, limited
 * to the given market (pass NULL to process all markets together -- still
 * deterministic since ordering is by side then order_id regardless of
 * market) and to the given account_id (pass NULL for every account).
 *
 * Account scoping exists for parallel runs: each backtest runner settles
 * only its own agent's orders, so another runner that has already reached
 * a later day cannot settle this agent's SELLs for a date before its BUYs
 * for that date have been submitted. SELL-before-BUY ordering holds
 * within whatever set of orders the filters select. An account_id that
 * matches no account simply selects nothing.
 *
 * On success, writes one settlement_result_t per processed order into
 * out_results (ordered: all SELL results first, then all BUY results, by
 * order_id within each group) and sets *num_results to how many orders
 * were processed.
 *
 * All or nothing on capacity: if the matching orders do not all fit
 * (more than max_results in total, or more than
 * BROKER_MAX_ORDERS_PER_SIDE on one side), no order is touched, every one
 * stays PENDING, *num_results is set to the number of matching orders
 * (the capacity that would be needed) and BROKER_ERR_TOO_MANY_ORDERS is
 * returned. A partial run is never reported as success.
 *
 * Corporate actions (include/corporate_actions.h): once the capacity
 * check has passed and before any order is processed, every corporate
 * action with an ex-date up to settlement_date that has not been
 * evaluated yet for the selected accounts (and market) is applied, and
 * due dividend / capital-return payments are credited. A refused run
 * (BROKER_ERR_TOO_MANY_ORDERS) applies none. A failure there returns
 * BROKER_ERR_DB with no order touched.
 *
 * Returns BROKER_ERR_DB only on a genuine DB-layer failure; individual
 * order rejections/no-VWAP-fills are reported via out_results, not via
 * the return code. */
broker_result_t broker_run_settlement(sqlite3 *db, const trading_config_t *cfg, const char *market,
                                       const char *account_id, int64_t settlement_date,
                                       settlement_result_t *out_results, int max_results, int *num_results);

#endif /* AI_TRADING_BROKER_H */
