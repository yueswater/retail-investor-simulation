#ifndef AI_TRADING_MARKET_H
#define AI_TRADING_MARKET_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"

/*
 * Market data access module.
 *
 * Reads from the `market_daily_bars` and `tradable_universe` tables
 * (sql/banking_schema.sql). These tables are expected to be populated by
 * the Python ETL pipeline (normalized parquet -> SQLite); this module only
 * defines the read-side query interface and the can_buy/can_sell rules, so
 * it can be developed and unit-tested independently of the ETL being
 * finished (tests insert their own rows directly).
 */

typedef struct {
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    int64_t trade_date;     /* YYYYMMDD */
    int64_t vwap_scaled;    /* valid only if vwap_valid */
    bool vwap_valid;        /* false if no bar row, or vwap column is NULL */
    bool has_bar;           /* true if a market_daily_bars row exists for this date */
    bool is_suspended;
    bool is_delisted;
    bool in_universe;       /* true if ticker/market is listed & active in tradable_universe for trade_date */
} market_day_info_t;

/* Looks up everything needed to decide tradability + execution price for
 * (ticker, market, trade_date) in one call. Always succeeds in filling
 * *out with sane defaults (has_bar=false, in_universe=false, etc.) when no
 * rows are found; returns false only on a genuine DB error. */
bool market_get_day_info(sqlite3 *db, const char *ticker, const char *market,
                          int64_t trade_date, market_day_info_t *out);

/* Convenience: returns true and fills *vwap_scaled_out if-and-only-if a
 * valid VWAP exists for (ticker, market, trade_date). This is the exact
 * gate used by the broker before it will fill any order: "若缺少當日有效
 * VWAP,訂單不得成交". */
bool market_get_vwap(sqlite3 *db, const char *ticker, const char *market,
                      int64_t trade_date, int64_t *vwap_scaled_out);

/* Whether the ticker is in the tradable universe (active range covers
 * trade_date) as of trade_date. */
bool market_is_in_universe(sqlite3 *db, const char *ticker, const char *market, int64_t trade_date);

/* Business rules derived from a market_day_info_t. In v1 these are
 * identical (suspended/delisted/out-of-universe blocks both sides), but
 * are kept as two distinct functions so a future phase can diverge (e.g.
 * allow sells but not buys during a halt) without changing callers. */
bool market_can_buy(const market_day_info_t *info);
bool market_can_sell(const market_day_info_t *info);

#endif /* AI_TRADING_MARKET_H */
