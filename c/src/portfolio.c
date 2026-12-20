#include "portfolio.h"

#include <string.h>

#include "money.h"

portfolio_result_t portfolio_get(sqlite3 *db, const char *account_id, const char *ticker,
                                  const char *market, position_t *out) {
    memset(out, 0, sizeof(*out));
    strncpy(out->account_id, account_id, sizeof(out->account_id) - 1);
    strncpy(out->ticker, ticker, sizeof(out->ticker) - 1);
    strncpy(out->market, market, sizeof(out->market) - 1);

    const char *sql =
        "SELECT shares, average_cost FROM positions "
        "WHERE account_id = ? AND ticker = ? AND market = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return PORTFOLIO_ERR_DB;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, market, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out->shares = sqlite3_column_int64(stmt, 0);
        out->average_cost_scaled = sqlite3_column_int64(stmt, 1);
        sqlite3_finalize(stmt);
        return PORTFOLIO_OK;
    }
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) return PORTFOLIO_NOT_FOUND;
    return PORTFOLIO_ERR_DB;
}

portfolio_result_t portfolio_list_by_account(sqlite3 *db, const char *account_id,
                                              position_t *out_positions, int max_positions,
                                              int *num_out) {
    *num_out = 0;
    const char *sql =
        "SELECT ticker, market, shares, average_cost FROM positions "
        "WHERE account_id = ? AND shares > 0 ORDER BY ticker, market;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return PORTFOLIO_ERR_DB;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);

    int count = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count >= max_positions) break;
        position_t *p = &out_positions[count];
        memset(p, 0, sizeof(*p));
        strncpy(p->account_id, account_id, sizeof(p->account_id) - 1);
        strncpy(p->ticker, (const char *)sqlite3_column_text(stmt, 0), sizeof(p->ticker) - 1);
        strncpy(p->market, (const char *)sqlite3_column_text(stmt, 1), sizeof(p->market) - 1);
        p->shares = sqlite3_column_int64(stmt, 2);
        p->average_cost_scaled = sqlite3_column_int64(stmt, 3);
        count++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return PORTFOLIO_ERR_DB;
    *num_out = count;
    return PORTFOLIO_OK;
}

bool portfolio_compute_unrealized_pnl(int64_t shares, int64_t average_cost_scaled,
                                       int64_t reference_price_scaled, int64_t *out_pnl_scaled) {
    int64_t diff;
    if (!money_sub(reference_price_scaled, average_cost_scaled, &diff)) return false;
    return money_mul_shares_price(shares, diff, out_pnl_scaled);
}

bool portfolio_weighted_average_cost(int64_t old_shares, int64_t old_average_cost_scaled,
                                     int64_t buy_shares, int64_t buy_total_cost_scaled,
                                     int64_t *out_new_average_cost_scaled) {
    if (buy_shares <= 0) return false;

    int64_t new_shares;
    if (!money_add(old_shares, buy_shares, &new_shares)) return false;
    if (new_shares <= 0) return false;

    int64_t old_total_cost_scaled;
    if (!money_mul_shares_price(old_shares, old_average_cost_scaled, &old_total_cost_scaled)) return false;

    int64_t combined_total_cost_scaled;
    if (!money_add(old_total_cost_scaled, buy_total_cost_scaled, &combined_total_cost_scaled)) return false;

    /* Weighted average, rounded half-up to the nearest 1/MONEY_SCALE unit
     * (i.e. exact integer division with explicit rounding, using a 128-bit
     * intermediate to avoid overflow on the numerator). */
    __int128 numerator = (__int128)combined_total_cost_scaled;
    __int128 denom = (__int128)new_shares;
    bool neg = (numerator < 0) != (denom < 0);
    __int128 abs_num = numerator < 0 ? -numerator : numerator;
    __int128 abs_den = denom < 0 ? -denom : denom;

    __int128 q = abs_num / abs_den;
    __int128 r = abs_num % abs_den;
    if (r * 2 >= abs_den) q += 1;

    __int128 result = neg ? -q : q;
    if (result > (__int128)INT64_MAX || result < (__int128)INT64_MIN) return false;

    *out_new_average_cost_scaled = (int64_t)result;
    return true;
}

bool portfolio_realized_pnl_on_sell(int64_t sell_shares, int64_t average_cost_scaled,
                                     int64_t net_proceeds_scaled, int64_t *out_realized_pnl_scaled) {
    int64_t cost_basis_scaled;
    if (!money_mul_shares_price(sell_shares, average_cost_scaled, &cost_basis_scaled)) return false;
    return money_sub(net_proceeds_scaled, cost_basis_scaled, out_realized_pnl_scaled);
}

bool portfolio_average_cost_from_total(int64_t total_cost_scaled, int64_t shares,
                                       int64_t *out_average_cost_scaled) {
    if (shares <= 0) return false;
    __int128 num = (__int128)total_cost_scaled;
    bool neg = num < 0;
    __int128 abs_num = neg ? -num : num;
    __int128 den = (__int128)shares;
    __int128 q = abs_num / den;
    if ((abs_num % den) * 2 >= den) q += 1;
    __int128 result = neg ? -q : q;
    if (result > (__int128)INT64_MAX || result < (__int128)INT64_MIN) return false;
    *out_average_cost_scaled = (int64_t)result;
    return true;
}
