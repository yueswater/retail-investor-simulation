#include "order.h"

#include <string.h>
#include <time.h>

#include "account.h"
#include "market.h"
#include "money.h"
#include "portfolio.h"

order_lot_type_t order_lot_type_for_shares(const trading_config_t *cfg, int64_t shares) {
    if (shares <= 0) return ORDER_LOT_ODD;
    if (cfg->board_lot_size <= 0) return ORDER_LOT_ROUND;
    return (shares % cfg->board_lot_size) == 0 ? ORDER_LOT_ROUND : ORDER_LOT_ODD;
}

order_validation_result_t order_validate_shares(const trading_config_t *cfg, int64_t shares) {
    if (shares <= 0) return ORDER_ERR_INVALID_SHARES;
    if (!cfg->allow_odd_lot && order_lot_type_for_shares(cfg, shares) == ORDER_LOT_ODD) {
        return ORDER_ERR_ODD_LOT_UNSUPPORTED;
    }
    return ORDER_OK;
}

order_validation_result_t order_validate_buy_fill(int64_t available_cash_scaled,
                                                    int64_t execution_price_scaled, int64_t shares,
                                                    int64_t fees_scaled) {
    int64_t gross;
    if (!money_mul_shares_price(shares, execution_price_scaled, &gross)) return ORDER_ERR_INVALID_ARGUMENT;
    int64_t total_cost;
    if (!money_add(gross, fees_scaled, &total_cost)) return ORDER_ERR_INVALID_ARGUMENT;
    if (total_cost > available_cash_scaled) return ORDER_ERR_INSUFFICIENT_CASH;
    return ORDER_OK;
}

order_validation_result_t order_validate_sell_fill(int64_t held_shares, int64_t shares) {
    if (shares > held_shares) return ORDER_ERR_INSUFFICIENT_SHARES;
    return ORDER_OK;
}

static order_validation_result_t load_existing_order_row(sqlite3 *db, sqlite3_int64 order_id,
                                                           order_t *out) {
    const char *sql =
        "SELECT order_id, client_order_id, account_id, ticker, market, side, lot_type, shares, "
        "trade_date, settlement_date, status, reject_reason, created_at FROM orders "
        "WHERE order_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ORDER_ERR_DB;
    sqlite3_bind_int64(stmt, 1, order_id);

    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return ORDER_ERR_DB;
    }

    memset(out, 0, sizeof(*out));
    out->order_id = sqlite3_column_int64(stmt, 0);
    strncpy(out->client_order_id, (const char *)sqlite3_column_text(stmt, 1), sizeof(out->client_order_id) - 1);
    strncpy(out->account_id, (const char *)sqlite3_column_text(stmt, 2), sizeof(out->account_id) - 1);
    strncpy(out->ticker, (const char *)sqlite3_column_text(stmt, 3), sizeof(out->ticker) - 1);
    strncpy(out->market, (const char *)sqlite3_column_text(stmt, 4), sizeof(out->market) - 1);
    out->side = (strcmp((const char *)sqlite3_column_text(stmt, 5), "BUY") == 0) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;
    out->lot_type = (strcmp((const char *)sqlite3_column_text(stmt, 6), "ROUND") == 0) ? ORDER_LOT_ROUND : ORDER_LOT_ODD;
    out->shares = sqlite3_column_int64(stmt, 7);
    out->trade_date = sqlite3_column_int64(stmt, 8);
    out->settlement_date = sqlite3_column_int64(stmt, 9);

    const char *status_str = (const char *)sqlite3_column_text(stmt, 10);
    if (strcmp(status_str, "PENDING") == 0) out->status = ORDER_STATUS_PENDING;
    else if (strcmp(status_str, "FILLED") == 0) out->status = ORDER_STATUS_FILLED;
    else if (strcmp(status_str, "REJECTED") == 0) out->status = ORDER_STATUS_REJECTED;
    else if (strcmp(status_str, "UNFILLED_NO_VWAP") == 0) out->status = ORDER_STATUS_UNFILLED_NO_VWAP;
    else out->status = ORDER_STATUS_CANCELLED;

    if (sqlite3_column_type(stmt, 11) != SQLITE_NULL) {
        strncpy(out->reject_reason, (const char *)sqlite3_column_text(stmt, 11), sizeof(out->reject_reason) - 1);
    }
    out->created_at = sqlite3_column_int64(stmt, 12);

    sqlite3_finalize(stmt);
    return ORDER_OK;
}

order_validation_result_t order_get(sqlite3 *db, int64_t order_id, const char *owner_account_id,
                                     order_t *out_order) {
    order_t tmp;
    order_validation_result_t rc = load_existing_order_row(db, order_id, &tmp);
    if (rc != ORDER_OK) return rc;
    if (strcmp(tmp.account_id, owner_account_id) != 0) {
        /* Deliberately indistinguishable from "not found" to avoid leaking
         * the existence of other accounts' orders. */
        return ORDER_ERR_ACCOUNT_NOT_FOUND;
    }
    *out_order = tmp;
    return ORDER_OK;
}

order_validation_result_t order_submit(sqlite3 *db, const trading_config_t *cfg,
                                        const char *account_id, const char *client_order_id,
                                        const char *ticker, const char *market, order_side_t side,
                                        order_lot_type_t lot_type, int64_t shares,
                                        int64_t trade_date, int64_t settlement_date,
                                        order_t *out_order) {
    memset(out_order, 0, sizeof(*out_order));
    /* The caller's lot_type is not trusted: it is derived from shares (see
     * order.h). */
    (void)lot_type;

    /* 1. Account must exist, be active and verified. */
    account_t acct;
    account_result_t acct_rc = account_get(db, account_id, &acct);
    if (acct_rc == ACCOUNT_ERR_NOT_FOUND) return ORDER_ERR_ACCOUNT_NOT_FOUND;
    if (acct_rc != ACCOUNT_OK) return ORDER_ERR_DB;
    if (!acct.is_active) return ORDER_ERR_ACCOUNT_INACTIVE;
    if (!acct.is_verified) return ORDER_ERR_ACCOUNT_NOT_VERIFIED;

    /* 2. Share count / lot-size validity. */
    order_validation_result_t shares_rc = order_validate_shares(cfg, shares);
    if (shares_rc != ORDER_OK) return shares_rc;
    order_lot_type_t derived_lot_type = order_lot_type_for_shares(cfg, shares);

    /* 3. Ticker must be tradable (in universe, not suspended/delisted) on
     * the trade date. */
    market_day_info_t info;
    if (!market_get_day_info(db, ticker, market, trade_date, &info)) return ORDER_ERR_DB;
    bool tradable = (side == ORDER_SIDE_BUY) ? market_can_buy(&info) : market_can_sell(&info);
    if (!tradable) return ORDER_ERR_TICKER_NOT_TRADABLE;

    /* 4. Idempotency: does this client_order_id already exist for this account? */
    {
        const char *sql =
            "SELECT order_id, ticker, market, side, shares, trade_date FROM orders "
            "WHERE account_id = ? AND client_order_id = ?;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ORDER_ERR_DB;
        sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, client_order_id, -1, SQLITE_TRANSIENT);

        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            int64_t existing_id = sqlite3_column_int64(stmt, 0);
            const char *existing_ticker = (const char *)sqlite3_column_text(stmt, 1);
            const char *existing_market = (const char *)sqlite3_column_text(stmt, 2);
            const char *existing_side = (const char *)sqlite3_column_text(stmt, 3);
            int64_t existing_shares = sqlite3_column_int64(stmt, 4);
            int64_t existing_trade_date = sqlite3_column_int64(stmt, 5);
            /* `shares` is deliberately part of this comparison: a
             * resubmission under the same deterministic client_order_id
             * (e.g. backtest_runner retrying the same day after a crash)
             * must only be treated as "the same order" if EVERYTHING about
             * it matches, including share count. Without this, a retry
             * that happens to carry a different share count than the
             * original (e.g. a different model response across restarts,
             * once DRY_RUN is ever turned off) would silently return the
             * OLD order instead of flagging the mismatch -- the caller
             * would believe its new share count was accepted when it
             * never was. */
            bool same = strcmp(existing_ticker, ticker) == 0 && strcmp(existing_market, market) == 0 &&
                        strcmp(existing_side, side == ORDER_SIDE_BUY ? "BUY" : "SELL") == 0 &&
                        existing_shares == shares && existing_trade_date == trade_date;
            sqlite3_finalize(stmt);
            if (same) {
                return load_existing_order_row(db, existing_id, out_order);
            }
            return ORDER_ERR_DUPLICATE_ORDER;
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return ORDER_ERR_DB;
    }

    /* 6. Same-day wash-trade ban: no opposite-side order for the same
     * ticker/market/trade_date that is still live (not rejected/cancelled). */
    {
        const char *opposite_side = (side == ORDER_SIDE_BUY) ? "SELL" : "BUY";
        const char *sql =
            "SELECT 1 FROM orders WHERE account_id = ? AND ticker = ? AND market = ? "
            "AND trade_date = ? AND side = ? AND status NOT IN ('REJECTED', 'CANCELLED') LIMIT 1;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ORDER_ERR_DB;
        sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, ticker, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, market, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 4, trade_date);
        sqlite3_bind_text(stmt, 5, opposite_side, -1, SQLITE_TRANSIENT);

        int rc = sqlite3_step(stmt);
        bool exists = (rc == SQLITE_ROW);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return ORDER_ERR_DB;
        if (exists) return ORDER_ERR_WASH_TRADE_SAME_DAY;
    }

    /* 7. Sell: pre-check against currently held shares (authoritative
     * re-check happens again at fill time inside ledger's transaction). */
    if (side == ORDER_SIDE_SELL) {
        position_t pos;
        portfolio_result_t prc = portfolio_get(db, account_id, ticker, market, &pos);
        int64_t held = (prc == PORTFOLIO_OK) ? pos.shares : 0;
        order_validation_result_t sell_rc = order_validate_sell_fill(held, shares);
        if (sell_rc != ORDER_OK) return sell_rc;
    }

    /* 8. All checks passed: insert the new PENDING order. The UNIQUE
     * constraints in the schema provide a second, DB-level line of
     * defense against duplicate/same-side-same-day races. */
    const char *ins_sql =
        "INSERT INTO orders (client_order_id, account_id, ticker, market, side, lot_type, shares, "
        "trade_date, settlement_date, status, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 'PENDING', ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, ins_sql, -1, &stmt, NULL) != SQLITE_OK) return ORDER_ERR_DB;
    sqlite3_bind_text(stmt, 1, client_order_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, side == ORDER_SIDE_BUY ? "BUY" : "SELL", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, derived_lot_type == ORDER_LOT_ROUND ? "ROUND" : "ODD", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, shares);
    sqlite3_bind_int64(stmt, 8, trade_date);
    sqlite3_bind_int64(stmt, 9, settlement_date);
    int64_t now = (int64_t)time(NULL);
    sqlite3_bind_int64(stmt, 10, now);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        if (rc == SQLITE_CONSTRAINT) return ORDER_ERR_DUPLICATE_ORDER;
        return ORDER_ERR_DB;
    }

    sqlite3_int64 new_id = sqlite3_last_insert_rowid(db);
    return load_existing_order_row(db, new_id, out_order);
}

order_validation_result_t order_list_by_account(sqlite3 *db, const char *owner_account_id,
                                                 order_t *out_orders, int max_orders, int *num_out) {
    *num_out = 0;
    const char *sql =
        "SELECT order_id, client_order_id, account_id, ticker, market, side, lot_type, shares, "
        "trade_date, settlement_date, status, reject_reason, created_at FROM orders "
        "WHERE account_id = ? ORDER BY order_id DESC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ORDER_ERR_DB;
    sqlite3_bind_text(stmt, 1, owner_account_id, -1, SQLITE_TRANSIENT);

    int count = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count >= max_orders) break;
        order_t *out = &out_orders[count];
        memset(out, 0, sizeof(*out));
        out->order_id = sqlite3_column_int64(stmt, 0);
        strncpy(out->client_order_id, (const char *)sqlite3_column_text(stmt, 1), sizeof(out->client_order_id) - 1);
        strncpy(out->account_id, (const char *)sqlite3_column_text(stmt, 2), sizeof(out->account_id) - 1);
        strncpy(out->ticker, (const char *)sqlite3_column_text(stmt, 3), sizeof(out->ticker) - 1);
        strncpy(out->market, (const char *)sqlite3_column_text(stmt, 4), sizeof(out->market) - 1);
        out->side = (strcmp((const char *)sqlite3_column_text(stmt, 5), "BUY") == 0) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;
        out->lot_type = (strcmp((const char *)sqlite3_column_text(stmt, 6), "ROUND") == 0) ? ORDER_LOT_ROUND : ORDER_LOT_ODD;
        out->shares = sqlite3_column_int64(stmt, 7);
        out->trade_date = sqlite3_column_int64(stmt, 8);
        out->settlement_date = sqlite3_column_int64(stmt, 9);

        const char *status_str = (const char *)sqlite3_column_text(stmt, 10);
        if (strcmp(status_str, "PENDING") == 0) out->status = ORDER_STATUS_PENDING;
        else if (strcmp(status_str, "FILLED") == 0) out->status = ORDER_STATUS_FILLED;
        else if (strcmp(status_str, "REJECTED") == 0) out->status = ORDER_STATUS_REJECTED;
        else if (strcmp(status_str, "UNFILLED_NO_VWAP") == 0) out->status = ORDER_STATUS_UNFILLED_NO_VWAP;
        else out->status = ORDER_STATUS_CANCELLED;

        if (sqlite3_column_type(stmt, 11) != SQLITE_NULL) {
            strncpy(out->reject_reason, (const char *)sqlite3_column_text(stmt, 11), sizeof(out->reject_reason) - 1);
        }
        out->created_at = sqlite3_column_int64(stmt, 12);
        count++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return ORDER_ERR_DB;
    *num_out = count;
    return ORDER_OK;
}
