#include "account.h"

#include <string.h>
#include <time.h>

#include "auth.h"
#include "corporate_actions.h"
#include "money.h"
#include "portfolio.h"

account_result_t account_create(sqlite3 *db, const char *account_id, const char *password,
                                 int64_t initial_cash_scaled) {
    if (!account_id || !password || initial_cash_scaled < 0) return ACCOUNT_ERR_INVALID_ARGUMENT;

    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return ACCOUNT_ERR_DB;

    const char *sql =
        "INSERT INTO accounts (account_id, password_salt, password_hash, cash_balance, "
        "reserved_cash, realized_pnl, is_active, is_verified, created_at) "
        "VALUES (?, '', '', ?, 0, 0, 1, 1, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return ACCOUNT_ERR_DB;
    }
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, initial_cash_scaled);
    sqlite3_bind_int64(stmt, 3, (int64_t)time(NULL));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        if (rc == SQLITE_CONSTRAINT) return ACCOUNT_ERR_ALREADY_EXISTS;
        return ACCOUNT_ERR_DB;
    }

    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return ACCOUNT_ERR_DB;
    }

    if (auth_set_password(db, account_id, password) != AUTH_OK) return ACCOUNT_ERR_DB;
    return ACCOUNT_OK;
}

account_result_t account_get(sqlite3 *db, const char *account_id, account_t *out) {
    memset(out, 0, sizeof(*out));
    const char *sql =
        "SELECT account_id, cash_balance, reserved_cash, realized_pnl, is_active, is_verified, "
        "created_at FROM accounts WHERE account_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ACCOUNT_ERR_DB;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return ACCOUNT_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return ACCOUNT_ERR_DB;
    }

    strncpy(out->account_id, (const char *)sqlite3_column_text(stmt, 0), sizeof(out->account_id) - 1);
    out->cash_balance_scaled = sqlite3_column_int64(stmt, 1);
    out->reserved_cash_scaled = sqlite3_column_int64(stmt, 2);
    out->realized_pnl_scaled = sqlite3_column_int64(stmt, 3);
    out->is_active = sqlite3_column_int(stmt, 4) != 0;
    out->is_verified = sqlite3_column_int(stmt, 5) != 0;
    out->created_at = sqlite3_column_int64(stmt, 6);

    sqlite3_finalize(stmt);
    return ACCOUNT_OK;
}

/* Finds the most recent available close/VWAP price for `ticker`/`market`
 * on or before as_of_date, used purely as a valuation reference for
 * unrealized PnL / market value reporting. Returns false if nothing is
 * found (caller then falls back to average_cost, i.e. zero unrealized
 * PnL for that position). */
static bool lookup_reference_price(sqlite3 *db, const char *ticker, const char *market,
                                    int64_t as_of_date, int64_t *out_price_scaled) {
    const char *sql =
        "SELECT COALESCE(vwap, close) FROM market_daily_bars "
        "WHERE ticker = ? AND market = ? AND trade_date <= ? "
        "AND COALESCE(vwap, close) IS NOT NULL "
        "ORDER BY trade_date DESC LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, as_of_date > 0 ? as_of_date : 99999999);

    bool found = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        *out_price_scaled = sqlite3_column_int64(stmt, 0);
        found = true;
    }
    sqlite3_finalize(stmt);
    return found;
}

account_result_t account_get_summary(sqlite3 *db, const char *account_id, int64_t as_of_date,
                                      account_summary_t *out) {
    account_t acct;
    account_result_t rc = account_get(db, account_id, &acct);
    if (rc != ACCOUNT_OK) return rc;

    memset(out, 0, sizeof(*out));
    strncpy(out->account_id, acct.account_id, sizeof(out->account_id) - 1);
    out->cash_balance_scaled = acct.cash_balance_scaled;
    out->realized_pnl_scaled = acct.realized_pnl_scaled;
    if (!money_sub(acct.cash_balance_scaled, acct.reserved_cash_scaled, &out->available_cash_scaled)) {
        return ACCOUNT_ERR_DB;
    }

    position_t positions[1024];
    int num_positions = 0;
    if (portfolio_list_by_account(db, account_id, positions, 1024, &num_positions) != PORTFOLIO_OK) {
        return ACCOUNT_ERR_DB;
    }

    int64_t total_market_value = 0;
    int64_t total_unrealized = 0;
    for (int i = 0; i < num_positions; i++) {
        position_t *p = &positions[i];
        int64_t ref_price = p->average_cost_scaled; /* fallback: no data => flat PnL */
        lookup_reference_price(db, p->ticker, p->market, as_of_date, &ref_price);

        int64_t mv;
        if (!money_mul_shares_price(p->shares, ref_price, &mv)) return ACCOUNT_ERR_DB;
        int64_t upnl;
        if (!portfolio_compute_unrealized_pnl(p->shares, p->average_cost_scaled, ref_price, &upnl)) {
            return ACCOUNT_ERR_DB;
        }

        if (!money_add(total_market_value, mv, &total_market_value)) return ACCOUNT_ERR_DB;
        if (!money_add(total_unrealized, upnl, &total_unrealized)) return ACCOUNT_ERR_DB;
    }

    if (!corporate_actions_cash_receivable(db, account_id, &out->cash_receivable_scaled)) return ACCOUNT_ERR_DB;

    out->holdings_market_value_scaled = total_market_value;
    out->unrealized_pnl_scaled = total_unrealized;
    if (!money_add(acct.cash_balance_scaled, total_market_value, &out->total_equity_scaled)) {
        return ACCOUNT_ERR_DB;
    }
    return ACCOUNT_OK;
}
