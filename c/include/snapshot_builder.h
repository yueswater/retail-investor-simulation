/*
 * snapshot_builder.h
 *
 * Renders the text an agent sees once per trading day T: market history,
 * indices, a liquid-stock universe, its own account, and what it did over
 * the last few days.
 *
 * Point-in-time rule (the whole reason this is its own, unit-tested
 * module): nothing dated after T may influence the text.
 *   - Stock bars and TWSE/TPEX indices: trade_date <= T only.
 *   - US indices: trade_date < T only. A US session dated the same
 *     calendar day as T closes after Taiwan's close, see
 *     python/etl/load_market_sqlite.py.
 *   - Holdings are valued here, at the latest close on or before T. The
 *     bank's GET /account/me valuation is NOT used for this, because it
 *     values holdings at the newest bar in the database, which during a
 *     backtest is the last day of the whole period.
 *   - Corporate actions: the bank's ledger (GET /corporate-actions/me) is
 *     already limited to events up to the date the account was settled
 *     through, but this module checks again: a ledger row with an ex-date
 *     after T is ignored entirely, and a payment counts as received only
 *     when the row is marked paid AND its payment date is on or before T.
 *     The market database's corporate_actions table is read only for
 *     events with ex_date == T (stock-table notes) and, by event id, for
 *     events with ex_date <= T (the per-share amount of the agent's own
 *     events). A cash amount whose final value was announced later
 *     (cash_amount_announced_date) is shown as the indicative amount until
 *     T is after that announcement date.
 *
 * Warm-up: market.sqlite may hold price and index history from before the
 * first backtest day (market_sqlite_meta key 'start'). The calendar passed
 * in then begins with those warm-up days, so lookback windows (returns,
 * the 20-day turnover window, "held since") can use them, while everything
 * the text says about the investment period (day K of N, the period
 * dates, recent decisions) starts at calendar[first_backtest_index].
 * Warm-up only adds older data; the rule above is unchanged.
 */
#ifndef AI_TRADING_SNAPSHOT_BUILDER_H
#define AI_TRADING_SNAPSHOT_BUILDER_H

#include <sqlite3.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SNAPSHOT_DEFAULT_UNIVERSE_SIZE 30
#define SNAPSHOT_MAX_UNIVERSE_SIZE 100
#define SNAPSHOT_DEFAULT_RECENT_DAYS 5

typedef struct {
    sqlite3 *market_db;         /* market.sqlite, reference data */
    sqlite3 *state_db;          /* backtest state (decision cache / notes); NULL = no memory section */
    const char *experiment_id;
    const char *agent_id;

    const int64_t *calendar;    /* trading dates, ascending, YYYYMMDD, warm-up days included */
    int calendar_len;
    int day_index;              /* calendar[day_index] is today (T) */
    /* calendar[first_backtest_index] is the first day of the investment
     * period; earlier entries are warm-up history. 0 (the default after
     * memset) means no warm-up. Must be <= day_index. */
    int first_backtest_index;

    /* Bodies of the bank's HTTP responses for this agent. Any may be NULL. */
    const char *account_json;   /* GET /account/me   (cash, available cash, realized P&L and
                                   cash_receivable_scaled are used; a missing receivable is 0) */
    const char *portfolio_json; /* GET /portfolio/me */
    const char *orders_json;    /* GET /orders/me    */
    const char *trades_json;    /* GET /trades/me    */
    /* GET /corporate-actions/me. NULL (an older bank, or the request
     * failed) means no corporate-action lines; the amount owed then comes
     * from account_json's cash_receivable_scaled alone. */
    const char *corporate_actions_json;

    int universe_size;          /* <= 0 selects SNAPSHOT_DEFAULT_UNIVERSE_SIZE */
    int recent_days;            /* <= 0 selects SNAPSHOT_DEFAULT_RECENT_DAYS */
    int64_t initial_cash_scaled;
} snapshot_inputs_t;

/* Returns a heap-allocated, NUL-terminated text (caller frees), or NULL on
 * invalid arguments / allocation failure. Never reads data dated after
 * calendar[day_index] (see the rule above). */
char *snapshot_build_text(const snapshot_inputs_t *in);

/* Index of the first backtest day in calendar: the first date >= the
 * 'start' value ('YYYY-MM-DD') in market_db's market_sqlite_meta table.
 * Returns 0 when the table or the key is absent (a database without a
 * warm-up period). Returns -1 when the value cannot be parsed, when no
 * calendar date is on or after it, or on invalid arguments. If
 * out_start_date is not NULL it receives the parsed start (YYYYMMDD), or
 * 0 when the key is absent. */
int snapshot_first_backtest_index(sqlite3 *market_db, const int64_t *calendar, int calendar_len,
                                  int64_t *out_start_date);

/* Account totals valued at the latest close on or before as_of_date. Used
 * for the end-of-run summary so it follows the same valuation rule as the
 * snapshot. Returns 0 on success. Returns -1 when market_db is NULL, when
 * account_json has no numeric cash_balance_scaled, or when portfolio_json
 * is NULL or not a JSON array ("[]" is a valid empty portfolio): an
 * unreadable body is an error, never a silent zero. out_receivable_scaled
 * receives account_json's cash_receivable_scaled (cash owed from
 * dividends and capital returns, not yet paid and not part of cash), 0
 * when the field is absent or negative. Total account value, as in the
 * snapshot, is cash + holdings value + receivable. Any out pointer may be
 * NULL. */
int snapshot_value_account(sqlite3 *market_db, int64_t as_of_date, const char *account_json,
                           const char *portfolio_json, int64_t *out_cash_scaled,
                           int64_t *out_holdings_value_scaled, int64_t *out_unrealized_scaled,
                           int64_t *out_realized_scaled, int64_t *out_receivable_scaled);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_SNAPSHOT_BUILDER_H */
