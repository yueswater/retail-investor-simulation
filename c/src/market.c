#include "market.h"

#include <string.h>

bool market_is_in_universe(sqlite3 *db, const char *ticker, const char *market, int64_t trade_date) {
    const char *sql =
        "SELECT 1 FROM tradable_universe "
        "WHERE ticker = ? AND market = ? AND is_active = 1 "
        "AND effective_from <= ? AND effective_to >= ? LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    sqlite3_bind_int64(stmt, 4, trade_date);

    bool found = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return found;
}

bool market_get_day_info(sqlite3 *db, const char *ticker, const char *market,
                          int64_t trade_date, market_day_info_t *out) {
    memset(out, 0, sizeof(*out));
    strncpy(out->ticker, ticker, sizeof(out->ticker) - 1);
    strncpy(out->market, market, sizeof(out->market) - 1);
    out->trade_date = trade_date;

    out->in_universe = market_is_in_universe(db, ticker, market, trade_date);

    const char *sql =
        "SELECT vwap, is_suspended, is_delisted FROM market_daily_bars "
        "WHERE ticker = ? AND market = ? AND trade_date = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out->has_bar = true;
        if (sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
            out->vwap_scaled = sqlite3_column_int64(stmt, 0);
            out->vwap_valid = true;
        }
        out->is_suspended = sqlite3_column_int(stmt, 1) != 0;
        out->is_delisted = sqlite3_column_int(stmt, 2) != 0;
    } else if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return false;
    }
    sqlite3_finalize(stmt);
    return true;
}

bool market_get_vwap(sqlite3 *db, const char *ticker, const char *market,
                      int64_t trade_date, int64_t *vwap_scaled_out) {
    market_day_info_t info;
    if (!market_get_day_info(db, ticker, market, trade_date, &info)) return false;
    if (!info.vwap_valid) return false;
    *vwap_scaled_out = info.vwap_scaled;
    return true;
}

bool market_can_buy(const market_day_info_t *info) {
    return info->in_universe && !info->is_suspended && !info->is_delisted;
}

bool market_can_sell(const market_day_info_t *info) {
    return info->in_universe && !info->is_suspended && !info->is_delisted;
}
