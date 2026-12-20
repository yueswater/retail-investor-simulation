#include "broker.h"

#include <stdio.h>
#include <string.h>

#include "corporate_actions.h"
#include "market.h"

typedef struct {
    int64_t order_id;
    order_side_t side;
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
} pending_order_ref_t;

/* Loads PENDING orders with the given settlement_date (and market and
 * account_id, each only if not NULL), ordered deterministically: side
 * ('SELL' < 'BUY' lexically works out backwards, so we query sells and
 * buys separately to make the ordering explicit and robust to any future
 * status/side spelling change), then order_id ascending within each side.
 *
 * *num_out is always set to the TOTAL number of matching rows, even when
 * that exceeds max_out; only the first max_out are stored in out. Returns
 * BROKER_ERR_TOO_MANY_ORDERS in that case, so the caller can refuse the
 * whole run instead of settling a silently truncated list. */
static broker_result_t load_pending_orders(sqlite3 *db, const char *market, const char *account_id,
                                            int64_t settlement_date, const char *side,
                                            pending_order_ref_t *out, int max_out, int *num_out) {
    *num_out = 0;
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT order_id, ticker, market FROM orders "
             "WHERE status = 'PENDING' AND settlement_date = ? AND side = ?%s%s "
             "ORDER BY order_id ASC;",
             market ? " AND market = ?" : "", account_id ? " AND account_id = ?" : "");

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return BROKER_ERR_DB;
    int param = 1;
    sqlite3_bind_int64(stmt, param++, settlement_date);
    sqlite3_bind_text(stmt, param++, side, -1, SQLITE_TRANSIENT);
    if (market) sqlite3_bind_text(stmt, param++, market, -1, SQLITE_TRANSIENT);
    if (account_id) sqlite3_bind_text(stmt, param++, account_id, -1, SQLITE_TRANSIENT);

    int rc;
    int count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count < max_out) {
            pending_order_ref_t *ref = &out[count];
            memset(ref, 0, sizeof(*ref));
            ref->order_id = sqlite3_column_int64(stmt, 0);
            ref->side = (strcmp(side, "BUY") == 0) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;
            strncpy(ref->ticker, (const char *)sqlite3_column_text(stmt, 1), sizeof(ref->ticker) - 1);
            strncpy(ref->market, (const char *)sqlite3_column_text(stmt, 2), sizeof(ref->market) - 1);
        }
        count++; /* keep counting past max_out so the caller learns the real total */
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return BROKER_ERR_DB;
    *num_out = count;
    return (count > max_out) ? BROKER_ERR_TOO_MANY_ORDERS : BROKER_OK;
}

static broker_result_t process_one(sqlite3 *db, const trading_config_t *cfg,
                                    const pending_order_ref_t *ref, int64_t settlement_date,
                                    settlement_result_t *result) {
    memset(result, 0, sizeof(*result));
    result->order_id = ref->order_id;
    result->side = ref->side;
    strncpy(result->ticker, ref->ticker, sizeof(result->ticker) - 1);
    strncpy(result->market, ref->market, sizeof(result->market) - 1);

    int64_t vwap_scaled = 0;
    bool have_vwap = market_get_vwap(db, ref->ticker, ref->market, settlement_date, &vwap_scaled);

    market_day_info_t info;
    if (!market_get_day_info(db, ref->ticker, ref->market, settlement_date, &info)) {
        return BROKER_ERR_DB;
    }
    bool tradable_today = (ref->side == ORDER_SIDE_BUY) ? market_can_buy(&info) : market_can_sell(&info);

    if (!have_vwap || !tradable_today) {
        ledger_fill_outcome_t outcome = ledger_mark_unfilled_no_vwap(db, ref->order_id);
        if (outcome == LEDGER_ERR_DB) return BROKER_ERR_DB;
        result->unfilled_no_vwap = true;
        return BROKER_OK;
    }

    trade_t trade;
    order_validation_result_t reject_reason = ORDER_OK;
    ledger_fill_outcome_t outcome =
        ledger_execute_fill(db, cfg, ref->order_id, vwap_scaled, &trade, &reject_reason);

    switch (outcome) {
        case LEDGER_FILLED:
            result->filled = true;
            result->trade = trade;
            break;
        case LEDGER_REJECTED:
            result->rejected = true;
            result->reject_reason = reject_reason;
            break;
        case LEDGER_ALREADY_PROCESSED:
            /* Another settlement run (e.g. after a crash/restart) already
             * decided this order; nothing to report as new. */
            break;
        case LEDGER_ERR_NOT_FOUND:
        case LEDGER_ERR_DB:
            return BROKER_ERR_DB;
    }
    return BROKER_OK;
}

broker_result_t broker_run_settlement(sqlite3 *db, const trading_config_t *cfg, const char *market,
                                       const char *account_id, int64_t settlement_date,
                                       settlement_result_t *out_results, int max_results, int *num_results) {
    if (!db || !cfg || !out_results || !num_results || max_results < 0) return BROKER_ERR_INVALID_ARGUMENT;
    *num_results = 0;

    /* Both lists are loaded BEFORE any order is processed, so the run can
     * be refused as a whole when it does not fit. Settling only part of
     * the list would break the guarantee that every SELL of this run is
     * decided before any BUY of it, and the remainder would sit PENDING
     * with nothing telling the caller. Processing a SELL never creates,
     * removes or re-statuses a BUY, so loading the BUYs early does not
     * change which BUYs are settled. */
    pending_order_ref_t sell_refs[BROKER_MAX_ORDERS_PER_SIDE];
    pending_order_ref_t buy_refs[BROKER_MAX_ORDERS_PER_SIDE];
    int num_sells = 0;
    int num_buys = 0;
    broker_result_t sell_rc = load_pending_orders(db, market, account_id, settlement_date, "SELL", sell_refs,
                                                  BROKER_MAX_ORDERS_PER_SIDE, &num_sells);
    if (sell_rc == BROKER_ERR_DB) return sell_rc;
    broker_result_t buy_rc = load_pending_orders(db, market, account_id, settlement_date, "BUY", buy_refs,
                                                 BROKER_MAX_ORDERS_PER_SIDE, &num_buys);
    if (buy_rc == BROKER_ERR_DB) return buy_rc;

    if (sell_rc == BROKER_ERR_TOO_MANY_ORDERS || buy_rc == BROKER_ERR_TOO_MANY_ORDERS ||
        num_sells > max_results - num_buys) {
        *num_results = num_sells + num_buys; /* the capacity the caller would need; nothing was settled */
        return BROKER_ERR_TOO_MANY_ORDERS;
    }

    /* Corporate actions with an ex-date up to settlement_date, for the
     * same accounts (and market) this call settles, BEFORE any of the
     * date's orders is filled: positions are then still the holdings at
     * the previous close, which is who is entitled on an ex-date of
     * settlement_date. Done after the capacity check so a refused run
     * changes nothing at all. Each event is applied in its own
     * transaction and recorded per (account, event), so a re-run after a
     * failure here or below never applies one twice. */
    if (corporate_actions_apply(db, market, account_id, settlement_date, NULL) != CA_OK) return BROKER_ERR_DB;

    /* Pass 1: SELL orders. */
    for (int i = 0; i < num_sells; i++) {
        broker_result_t prc = process_one(db, cfg, &sell_refs[i], settlement_date, &out_results[*num_results]);
        if (prc != BROKER_OK) return prc;
        (*num_results)++;
    }

    /* Pass 2: BUY orders (processed after all sells, so sell proceeds are
     * already reflected in cash_balance when buy orders are checked). */
    for (int i = 0; i < num_buys; i++) {
        broker_result_t prc = process_one(db, cfg, &buy_refs[i], settlement_date, &out_results[*num_results]);
        if (prc != BROKER_OK) return prc;
        (*num_results)++;
    }

    return BROKER_OK;
}
