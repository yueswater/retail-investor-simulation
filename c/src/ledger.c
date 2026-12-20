#include "ledger.h"

#include <string.h>
#include <time.h>

#include "money.h"
#include "portfolio.h"

static ledger_fill_outcome_t rollback_and(sqlite3 *db, ledger_fill_outcome_t outcome) {
    sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return outcome;
}

/* Reads the orders row needed to process a fill. Returns true on success. */
typedef struct {
    int64_t order_id;
    char account_id[ACCOUNT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    order_side_t side;
    int64_t shares;
    int64_t settlement_date;
    bool is_pending;
} order_row_t;

static bool load_order_for_fill(sqlite3 *db, int64_t order_id, order_row_t *out, bool *found) {
    const char *sql =
        "SELECT account_id, ticker, market, side, shares, settlement_date, status FROM orders "
        "WHERE order_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, order_id);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        *found = false;
        sqlite3_finalize(stmt);
        return true;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return false;
    }

    *found = true;
    memset(out, 0, sizeof(*out));
    out->order_id = order_id;
    strncpy(out->account_id, (const char *)sqlite3_column_text(stmt, 0), sizeof(out->account_id) - 1);
    strncpy(out->ticker, (const char *)sqlite3_column_text(stmt, 1), sizeof(out->ticker) - 1);
    strncpy(out->market, (const char *)sqlite3_column_text(stmt, 2), sizeof(out->market) - 1);
    out->side = (strcmp((const char *)sqlite3_column_text(stmt, 3), "BUY") == 0) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;
    out->shares = sqlite3_column_int64(stmt, 4);
    out->settlement_date = sqlite3_column_int64(stmt, 5);
    out->is_pending = strcmp((const char *)sqlite3_column_text(stmt, 6), "PENDING") == 0;

    sqlite3_finalize(stmt);
    return true;
}

static bool reject_order(sqlite3 *db, int64_t order_id, const char *reason) {
    const char *sql = "UPDATE orders SET status='REJECTED', reject_reason=?, decided_at=? WHERE order_id=?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, reason, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, (int64_t)time(NULL));
    sqlite3_bind_int64(stmt, 3, order_id);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

ledger_fill_outcome_t ledger_mark_unfilled_no_vwap(sqlite3 *db, int64_t order_id) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return LEDGER_ERR_DB;

    order_row_t row;
    bool found = false;
    if (!load_order_for_fill(db, order_id, &row, &found)) return rollback_and(db, LEDGER_ERR_DB);
    if (!found) return rollback_and(db, LEDGER_ERR_NOT_FOUND);
    if (!row.is_pending) return rollback_and(db, LEDGER_ALREADY_PROCESSED);

    const char *sql = "UPDATE orders SET status='UNFILLED_NO_VWAP', decided_at=? WHERE order_id=?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
    sqlite3_bind_int64(stmt, 1, (int64_t)time(NULL));
    sqlite3_bind_int64(stmt, 2, order_id);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return rollback_and(db, LEDGER_ERR_DB);

    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
    return LEDGER_FILLED; /* status transition succeeded; caller treats as "done" */
}

ledger_fill_outcome_t ledger_execute_fill(sqlite3 *db, const trading_config_t *cfg, int64_t order_id,
                                           int64_t execution_price_scaled, trade_t *out_trade,
                                           order_validation_result_t *out_reject_reason) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return LEDGER_ERR_DB;

    order_row_t order;
    bool found = false;
    if (!load_order_for_fill(db, order_id, &order, &found)) return rollback_and(db, LEDGER_ERR_DB);
    if (!found) return rollback_and(db, LEDGER_ERR_NOT_FOUND);
    if (!order.is_pending) return rollback_and(db, LEDGER_ALREADY_PROCESSED);

    /* Re-read current cash balance fresh, inside the write-locked
     * transaction -- this is the authoritative check, never stale. */
    int64_t cash_balance_scaled = 0, reserved_cash_scaled = 0;
    {
        const char *sql = "SELECT cash_balance, reserved_cash FROM accounts WHERE account_id = ?;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
        sqlite3_bind_text(stmt, 1, order.account_id, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            return rollback_and(db, LEDGER_ERR_DB);
        }
        cash_balance_scaled = sqlite3_column_int64(stmt, 0);
        reserved_cash_scaled = sqlite3_column_int64(stmt, 1);
        sqlite3_finalize(stmt);
    }
    int64_t available_cash_scaled;
    if (!money_sub(cash_balance_scaled, reserved_cash_scaled, &available_cash_scaled)) {
        return rollback_and(db, LEDGER_ERR_DB);
    }

    /* Re-read current position fresh, inside the write-locked transaction. */
    position_t pos;
    portfolio_result_t prc = portfolio_get(db, order.account_id, order.ticker, order.market, &pos);
    if (prc == PORTFOLIO_ERR_DB) return rollback_and(db, LEDGER_ERR_DB);
    int64_t held_shares = (prc == PORTFOLIO_OK) ? pos.shares : 0;
    int64_t average_cost_scaled = (prc == PORTFOLIO_OK) ? pos.average_cost_scaled : 0;

    int64_t gross_amount_scaled;
    if (!money_mul_shares_price(order.shares, execution_price_scaled, &gross_amount_scaled)) {
        return rollback_and(db, LEDGER_ERR_DB);
    }

    int64_t commission_scaled;
    if (!money_apply_rate_rounded(gross_amount_scaled, cfg->commission_rate_scaled,
                                   cfg->fee_rounding_unit_scaled, cfg->fee_rounding_mode,
                                   &commission_scaled)) {
        return rollback_and(db, LEDGER_ERR_DB);
    }
    /* Commission floor, chosen by share count: orders under one board lot
     * use the odd-lot floor, orders of one board lot or more use the
     * board-lot floor (see trading_config_min_commission()). The floor is
     * applied after rounding, so it is always a whole amount of the
     * configured floor. No floor applies to the transaction tax beyond
     * cfg->min_tax_scaled. */
    int64_t min_commission_scaled = trading_config_min_commission(cfg, order.shares);
    if (commission_scaled < min_commission_scaled) commission_scaled = min_commission_scaled;

    int64_t tax_scaled = 0;
    if (order.side == ORDER_SIDE_SELL) {
        if (!money_apply_rate_rounded(gross_amount_scaled, cfg->sell_transaction_tax_rate_scaled,
                                       cfg->fee_rounding_unit_scaled, cfg->fee_rounding_mode,
                                       &tax_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (tax_scaled < cfg->min_tax_scaled) tax_scaled = cfg->min_tax_scaled;
    }

    int64_t net_cash_delta_scaled = 0;
    int64_t realized_pnl_delta_scaled = 0;
    int64_t new_shares = 0;
    int64_t new_average_cost_scaled = average_cost_scaled;

    if (order.side == ORDER_SIDE_BUY) {
        order_validation_result_t v = order_validate_buy_fill(available_cash_scaled, execution_price_scaled,
                                                                order.shares, commission_scaled);
        if (v != ORDER_OK) {
            if (!reject_order(db, order_id, "INSUFFICIENT_CASH")) return rollback_and(db, LEDGER_ERR_DB);
            if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
            if (out_reject_reason) *out_reject_reason = v;
            return LEDGER_REJECTED;
        }

        int64_t total_cost_scaled;
        if (!money_add(gross_amount_scaled, commission_scaled, &total_cost_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!money_sub(cash_balance_scaled, total_cost_scaled, &cash_balance_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!portfolio_weighted_average_cost(held_shares, average_cost_scaled, order.shares,
                                              total_cost_scaled, &new_average_cost_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!money_add(held_shares, order.shares, &new_shares)) return rollback_and(db, LEDGER_ERR_DB);
        net_cash_delta_scaled = -total_cost_scaled;
        realized_pnl_delta_scaled = 0;
    } else {
        order_validation_result_t v = order_validate_sell_fill(held_shares, order.shares);
        if (v != ORDER_OK) {
            if (!reject_order(db, order_id, "INSUFFICIENT_SHARES")) return rollback_and(db, LEDGER_ERR_DB);
            if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
            if (out_reject_reason) *out_reject_reason = v;
            return LEDGER_REJECTED;
        }

        int64_t net_proceeds_scaled;
        if (!money_sub(gross_amount_scaled, commission_scaled, &net_proceeds_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!money_sub(net_proceeds_scaled, tax_scaled, &net_proceeds_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!money_add(cash_balance_scaled, net_proceeds_scaled, &cash_balance_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!portfolio_realized_pnl_on_sell(order.shares, average_cost_scaled, net_proceeds_scaled,
                                             &realized_pnl_delta_scaled)) {
            return rollback_and(db, LEDGER_ERR_DB);
        }
        if (!money_sub(held_shares, order.shares, &new_shares)) return rollback_and(db, LEDGER_ERR_DB);
        new_average_cost_scaled = average_cost_scaled; /* unchanged by selling */
        net_cash_delta_scaled = net_proceeds_scaled;
    }

    int64_t now = (int64_t)time(NULL);

    /* --- Persist: accounts.cash_balance (+realized_pnl on sell) --- */
    {
        const char *sql = order.side == ORDER_SIDE_SELL
                               ? "UPDATE accounts SET cash_balance = ?, realized_pnl = realized_pnl + ? WHERE account_id = ?;"
                               : "UPDATE accounts SET cash_balance = ? WHERE account_id = ?;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
        if (order.side == ORDER_SIDE_SELL) {
            sqlite3_bind_int64(stmt, 1, cash_balance_scaled);
            sqlite3_bind_int64(stmt, 2, realized_pnl_delta_scaled);
            sqlite3_bind_text(stmt, 3, order.account_id, -1, SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_int64(stmt, 1, cash_balance_scaled);
            sqlite3_bind_text(stmt, 2, order.account_id, -1, SQLITE_TRANSIENT);
        }
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return rollback_and(db, LEDGER_ERR_DB);
    }

    /* --- Persist: positions upsert --- */
    {
        const char *sql =
            "INSERT INTO positions (account_id, ticker, market, shares, average_cost, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(account_id, ticker, market) DO UPDATE SET "
            "shares = excluded.shares, average_cost = excluded.average_cost, updated_at = excluded.updated_at;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
        sqlite3_bind_text(stmt, 1, order.account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, order.ticker, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, order.market, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 4, new_shares);
        sqlite3_bind_int64(stmt, 5, new_average_cost_scaled);
        sqlite3_bind_int64(stmt, 6, now);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return rollback_and(db, LEDGER_ERR_DB);
    }

    /* --- Persist: trades row (order_id UNIQUE prevents double-fill) --- */
    sqlite3_int64 trade_id = 0;
    {
        const char *sql =
            "INSERT INTO trades (order_id, account_id, ticker, market, side, shares, execution_price, "
            "gross_amount, commission, tax, net_cash_delta, realized_pnl_delta, settlement_date, executed_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
        sqlite3_bind_int64(stmt, 1, order_id);
        sqlite3_bind_text(stmt, 2, order.account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, order.ticker, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, order.market, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, order.side == ORDER_SIDE_BUY ? "BUY" : "SELL", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 6, order.shares);
        sqlite3_bind_int64(stmt, 7, execution_price_scaled);
        sqlite3_bind_int64(stmt, 8, gross_amount_scaled);
        sqlite3_bind_int64(stmt, 9, commission_scaled);
        sqlite3_bind_int64(stmt, 10, tax_scaled);
        sqlite3_bind_int64(stmt, 11, net_cash_delta_scaled);
        sqlite3_bind_int64(stmt, 12, realized_pnl_delta_scaled);
        sqlite3_bind_int64(stmt, 13, order.settlement_date);
        sqlite3_bind_int64(stmt, 14, now);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return rollback_and(db, LEDGER_ERR_DB);
        trade_id = sqlite3_last_insert_rowid(db);
    }

    /* --- Persist: order status -> FILLED --- */
    {
        const char *sql = "UPDATE orders SET status='FILLED', decided_at=? WHERE order_id=?;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);
        sqlite3_bind_int64(stmt, 1, now);
        sqlite3_bind_int64(stmt, 2, order_id);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) return rollback_and(db, LEDGER_ERR_DB);
    }

    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) return rollback_and(db, LEDGER_ERR_DB);

    if (out_trade) {
        memset(out_trade, 0, sizeof(*out_trade));
        out_trade->trade_id = trade_id;
        out_trade->order_id = order_id;
        strncpy(out_trade->account_id, order.account_id, sizeof(out_trade->account_id) - 1);
        strncpy(out_trade->ticker, order.ticker, sizeof(out_trade->ticker) - 1);
        strncpy(out_trade->market, order.market, sizeof(out_trade->market) - 1);
        out_trade->side = order.side;
        out_trade->shares = order.shares;
        out_trade->execution_price_scaled = execution_price_scaled;
        out_trade->gross_amount_scaled = gross_amount_scaled;
        out_trade->commission_scaled = commission_scaled;
        out_trade->tax_scaled = tax_scaled;
        out_trade->net_cash_delta_scaled = net_cash_delta_scaled;
        out_trade->realized_pnl_delta_scaled = realized_pnl_delta_scaled;
        out_trade->settlement_date = order.settlement_date;
        out_trade->executed_at = now;
    }
    return LEDGER_FILLED;
}

bool ledger_list_trades_by_account(sqlite3 *db, const char *account_id, trade_t *out_trades,
                                    int max_trades, int *num_out) {
    *num_out = 0;
    const char *sql =
        "SELECT trade_id, order_id, account_id, ticker, market, side, shares, execution_price, "
        "gross_amount, commission, tax, net_cash_delta, realized_pnl_delta, settlement_date, executed_at "
        "FROM trades WHERE account_id = ? ORDER BY trade_id DESC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);

    int count = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count >= max_trades) break;
        trade_t *t = &out_trades[count];
        memset(t, 0, sizeof(*t));
        t->trade_id = sqlite3_column_int64(stmt, 0);
        t->order_id = sqlite3_column_int64(stmt, 1);
        strncpy(t->account_id, (const char *)sqlite3_column_text(stmt, 2), sizeof(t->account_id) - 1);
        strncpy(t->ticker, (const char *)sqlite3_column_text(stmt, 3), sizeof(t->ticker) - 1);
        strncpy(t->market, (const char *)sqlite3_column_text(stmt, 4), sizeof(t->market) - 1);
        t->side = (strcmp((const char *)sqlite3_column_text(stmt, 5), "BUY") == 0) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;
        t->shares = sqlite3_column_int64(stmt, 6);
        t->execution_price_scaled = sqlite3_column_int64(stmt, 7);
        t->gross_amount_scaled = sqlite3_column_int64(stmt, 8);
        t->commission_scaled = sqlite3_column_int64(stmt, 9);
        t->tax_scaled = sqlite3_column_int64(stmt, 10);
        t->net_cash_delta_scaled = sqlite3_column_int64(stmt, 11);
        t->realized_pnl_delta_scaled = sqlite3_column_int64(stmt, 12);
        t->settlement_date = sqlite3_column_int64(stmt, 13);
        t->executed_at = sqlite3_column_int64(stmt, 14);
        count++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return false;
    *num_out = count;
    return true;
}
