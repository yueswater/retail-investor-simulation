#ifndef AI_TRADING_TEST_HELPERS_H
#define AI_TRADING_TEST_HELPERS_H

#include <stdio.h>
#include <stdlib.h>

#include "dbutil.h"

/* Minimal CTest-friendly assertion macros: on failure, print a message to
 * stderr (with file:line) and exit(1) immediately, which CTest reports as
 * a failed test. No external test framework dependency. */

#define T_ASSERT(cond)                                                                 \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "ASSERT FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

#define T_ASSERT_EQ_I64(a, b)                                                                     \
    do {                                                                                          \
        long long _a = (long long)(a), _b = (long long)(b);                                      \
        if (_a != _b) {                                                                           \
            fprintf(stderr, "ASSERT_EQ FAILED %s:%d: %s (%lld) != %s (%lld)\n", __FILE__,         \
                    __LINE__, #a, _a, #b, _b);                                                    \
            exit(1);                                                                              \
        }                                                                                         \
    } while (0)

/* Opens a throwaway in-memory SQLite DB with the full banking schema
 * applied. Aborts the test process on failure (there is no recovering
 * from a DB that won't even open in a unit test). */
static inline sqlite3 *test_open_db(void) {
    sqlite3 *db = NULL;
    if (db_open_with_schema(":memory:", BANKING_SCHEMA_SQL_PATH, &db) != 0) {
        fprintf(stderr, "test_open_db: failed to open/initialize in-memory DB with schema %s\n",
                BANKING_SCHEMA_SQL_PATH);
        exit(1);
    }
    return db;
}

/* Inserts (or replaces) one market_daily_bars row and ensures the ticker
 * is listed in tradable_universe, in one call -- convenience for tests
 * that just want "this ticker trades normally on this date with this
 * VWAP". Pass vwap_scaled = -1 for "no VWAP available that day" and/or
 * suspended/delisted = 1 to model a halt/delisting. */
static inline void test_seed_bar(sqlite3 *db, const char *ticker, const char *market,
                                  long long trade_date, long long vwap_scaled, int suspended,
                                  int delisted) {
    char sql[512];
    snprintf(sql, sizeof(sql),
              "INSERT OR IGNORE INTO tradable_universe (ticker, market, effective_from, effective_to, is_active) "
              "VALUES ('%s', '%s', 0, 99999999, 1);",
              ticker, market);
    sqlite3_exec(db, sql, NULL, NULL, NULL);

    if (vwap_scaled < 0) {
        snprintf(sql, sizeof(sql),
                  "INSERT OR REPLACE INTO market_daily_bars (ticker, market, trade_date, vwap, is_suspended, is_delisted) "
                  "VALUES ('%s', '%s', %lld, NULL, %d, %d);",
                  ticker, market, trade_date, suspended, delisted);
    } else {
        snprintf(sql, sizeof(sql),
                  "INSERT OR REPLACE INTO market_daily_bars (ticker, market, trade_date, close, vwap, is_suspended, is_delisted) "
                  "VALUES ('%s', '%s', %lld, %lld, %lld, %d, %d);",
                  ticker, market, trade_date, vwap_scaled, vwap_scaled, suspended, delisted);
    }
    sqlite3_exec(db, sql, NULL, NULL, NULL);
}

#endif /* AI_TRADING_TEST_HELPERS_H */
