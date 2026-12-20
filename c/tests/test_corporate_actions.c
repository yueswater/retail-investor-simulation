/*
 * test_corporate_actions.c
 *
 * Corporate actions applied by the broker during settlement
 * (include/corporate_actions.h): cash dividends, stock dividends, combined
 * dividends, capital reductions, par-value changes and share conversions.
 * Every test runs on an in-memory database with the full banking schema.
 *
 * Most tests use a fee-free trading config so every expected amount can
 * be checked by hand; the full-sequence test uses the default fees and
 * checks cash against the sum of all recorded cash flows.
 */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include <stdlib.h>
#include <string.h>

#include "account.h"
#include "broker.h"
#include "config.h"
#include "corporate_actions.h"
#include "ledger.h"
#include "money.h"
#include "order.h"
#include "portfolio.h"
#include "test_helpers.h"

#define NUL_I64 INT64_MIN /* "store NULL" in insert_event() */
#define E12(whole, frac12) ((int64_t)(whole) * CA_PER_SHARE_SCALE + (int64_t)(frac12))
#define TWD(x) ((int64_t)(x) * MONEY_SCALE)

/* ---- fixtures -------------------------------------------------------------- */

static void free_config(trading_config_t *cfg) {
    trading_config_default(cfg);
    cfg->commission_rate_scaled = 0;
    cfg->sell_transaction_tax_rate_scaled = 0;
    cfg->min_commission_scaled = 0;
    cfg->min_commission_odd_lot_scaled = 0;
}

static void bind_i64_or_null(sqlite3_stmt *stmt, int idx, int64_t v) {
    if (v == NUL_I64) {
        sqlite3_bind_null(stmt, idx);
    } else {
        sqlite3_bind_int64(stmt, idx, v);
    }
}

static void bind_text_or_null(sqlite3_stmt *stmt, int idx, const char *t) {
    if (t) {
        sqlite3_bind_text(stmt, idx, t, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, idx);
    }
}

typedef struct {
    const char *event_id, *market, *ticker, *action_type;
    int64_t ex_date;
    int64_t cash_e12, stock_e12, exchange_e12, cash_return_e12; /* NUL_I64 = NULL */
    int64_t payment_date;                                       /* NUL_I64 = NULL */
    const char *target_market, *target_ticker;
    int64_t indicative_e12, announced_date; /* NUL_I64 = NULL */
} ev_spec_t;

static void insert_event(sqlite3 *db, const ev_spec_t *e) {
    const char *sql =
        "INSERT INTO corporate_actions (event_id, market, ticker, ex_date, action_type, cash_dividend_e12, "
        "stock_dividend_ratio_e12, share_exchange_ratio_e12, cash_return_per_share_e12, payment_date, "
        "target_market, target_ticker, indicative_cash_dividend_e12, cash_amount_announced_date, currency) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,'NTD');";
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_text(stmt, 1, e->event_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, e->market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, e->ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, e->ex_date);
    sqlite3_bind_text(stmt, 5, e->action_type, -1, SQLITE_TRANSIENT);
    bind_i64_or_null(stmt, 6, e->cash_e12);
    bind_i64_or_null(stmt, 7, e->stock_e12);
    bind_i64_or_null(stmt, 8, e->exchange_e12);
    bind_i64_or_null(stmt, 9, e->cash_return_e12);
    bind_i64_or_null(stmt, 10, e->payment_date);
    bind_text_or_null(stmt, 11, e->target_market);
    bind_text_or_null(stmt, 12, e->target_ticker);
    bind_i64_or_null(stmt, 13, e->indicative_e12);
    bind_i64_or_null(stmt, 14, e->announced_date);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
}

static ev_spec_t cash_event(const char *id, const char *ticker, int64_t ex_date, int64_t cash_e12, int64_t pay) {
    ev_spec_t e = {id, "TWSE", ticker, "cash_dividend", ex_date, cash_e12, E12(0, 0), NUL_I64, NUL_I64, pay,
                   NULL, NULL, NUL_I64, NUL_I64};
    return e;
}

static ev_spec_t stock_event(const char *id, const char *ticker, int64_t ex_date, int64_t ratio_e12) {
    ev_spec_t e = {id, "TWSE", ticker, "stock_dividend", ex_date, E12(0, 0), ratio_e12, NUL_I64, NUL_I64, NUL_I64,
                   NULL, NULL, NUL_I64, NUL_I64};
    return e;
}

/* Bars for every date in dates[] at one VWAP. */
static void seed_bars(sqlite3 *db, const char *ticker, const char *market, const long long *dates, int n,
                      int64_t vwap) {
    for (int i = 0; i < n; i++) test_seed_bar(db, ticker, market, dates[i], vwap, 0, 0);
}

static void settle(sqlite3 *db, const trading_config_t *cfg, const char *account_id, int64_t date) {
    settlement_result_t results[16];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, cfg, NULL, account_id, date, results, 16, &n) == BROKER_OK);
}

static void place(sqlite3 *db, const trading_config_t *cfg, const char *account_id, const char *coid,
                  const char *ticker, order_side_t side, int64_t shares, int64_t trade_date, int64_t settle_date) {
    order_t order;
    T_ASSERT(order_submit(db, cfg, account_id, coid, ticker, "TWSE", side, ORDER_LOT_ROUND, shares, trade_date,
                          settle_date, &order) == ORDER_OK);
}

/* Holdings at the previous close, set directly (no order history). */
static void set_position(sqlite3 *db, const char *account_id, const char *ticker, const char *market, int64_t shares,
                         int64_t avg_scaled) {
    char sql[512];
    snprintf(sql, sizeof(sql),
             "INSERT OR REPLACE INTO positions (account_id, ticker, market, shares, average_cost, updated_at) "
             "VALUES ('%s', '%s', '%s', %lld, %lld, 0);",
             account_id, ticker, market, (long long)shares, (long long)avg_scaled);
    T_ASSERT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
}

static int64_t cash_of(sqlite3 *db, const char *account_id) {
    account_t a;
    T_ASSERT(account_get(db, account_id, &a) == ACCOUNT_OK);
    return a.cash_balance_scaled;
}

static int64_t realized_of(sqlite3 *db, const char *account_id) {
    account_t a;
    T_ASSERT(account_get(db, account_id, &a) == ACCOUNT_OK);
    return a.realized_pnl_scaled;
}

static int64_t receivable_of(sqlite3 *db, const char *account_id) {
    int64_t r = -1;
    T_ASSERT(corporate_actions_cash_receivable(db, account_id, &r));
    account_summary_t s;
    T_ASSERT(account_get_summary(db, account_id, 0, &s) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(s.cash_receivable_scaled, r); /* the summary carries the same number */
    return r;
}

static position_t pos_of(sqlite3 *db, const char *account_id, const char *ticker, const char *market) {
    position_t p;
    portfolio_result_t rc = portfolio_get(db, account_id, ticker, market, &p);
    T_ASSERT(rc == PORTFOLIO_OK || rc == PORTFOLIO_NOT_FOUND);
    return p;
}

static int ledger_rows(sqlite3 *db, const char *account_id, ca_ledger_entry_t *out, int max) {
    int n = 0;
    T_ASSERT(corporate_actions_list_ledger(db, account_id, out, max, &n));
    return n;
}

/* Asserts the account's position, cash, realized P&L and receivable. */
static void expect_state(sqlite3 *db, const char *account_id, const char *ticker, int64_t shares, int64_t avg,
                         int64_t cash, int64_t realized, int64_t receivable) {
    position_t p = pos_of(db, account_id, ticker, "TWSE");
    T_ASSERT_EQ_I64(p.shares, shares);
    if (shares > 0) T_ASSERT_EQ_I64(p.average_cost_scaled, avg);
    T_ASSERT_EQ_I64(cash_of(db, account_id), cash);
    T_ASSERT_EQ_I64(realized_of(db, account_id), realized);
    T_ASSERT_EQ_I64(receivable_of(db, account_id), receivable);
}

/* ---- tests ----------------------------------------------------------------- */

/* Integer arithmetic: truncation to whole TWD, 12-decimal amounts exact. */
static void test_pure_arithmetic(void) {
    int64_t v = 0, sh = 0, fr = 0;
    /* 5.000012 per share: 1,000 shares -> 5,000.012 -> NT$5,000;
     * 1,000,000 shares -> exactly NT$5,000,012. */
    T_ASSERT(corporate_actions_cash_amount(1000, E12(5, 12000000), &v));
    T_ASSERT_EQ_I64(v, TWD(5000));
    T_ASSERT(corporate_actions_cash_amount(1000000, E12(5, 12000000), &v));
    T_ASSERT_EQ_I64(v, TWD(5000012));
    T_ASSERT(corporate_actions_cash_amount(999, E12(0, 999999999999), &v)); /* 998.999... -> 998 */
    T_ASSERT_EQ_I64(v, TWD(998));
    T_ASSERT(!corporate_actions_cash_amount(-1, E12(1, 0), &v));

    T_ASSERT(corporate_actions_scale_shares(1234, E12(0, 102345678901), &sh, &fr));
    T_ASSERT_EQ_I64(sh, 126);
    T_ASSERT_EQ_I64(fr, 294567763834); /* 0.294567763834 share dropped */
    T_ASSERT(corporate_actions_scale_shares(1001, E12(0, 599999987654), &sh, &fr));
    T_ASSERT_EQ_I64(sh, 600);
    T_ASSERT_EQ_I64(fr, 599987641654);

    int64_t avg = 0;
    T_ASSERT(portfolio_average_cost_from_total(TWD(123400), 1360, &avg));
    T_ASSERT_EQ_I64(avg, 907353); /* 90.73529... -> 90.7353 */
    T_ASSERT(!portfolio_average_cost_from_total(TWD(1), 0, &avg));
}

/* Rule a, the whole life cycle: before the ex-date, on it, between it and
 * the payment date, on the payment date and after; repeated settles. */
static void test_cash_dividend_lifecycle(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", TWD(2000000)) == ACCOUNT_OK);
    const long long days[] = {20251208, 20251209, 20251210, 20251211, 20251212, 20260107, 20260108, 20260109};
    seed_bars(db, "2330", "TWSE", days, 8, TWD(1000));
    ev_spec_t ev = cash_event("tsmc-q", "2330", 20251211, E12(5, 12000000), 20260108);
    insert_event(db, &ev);

    place(db, &cfg, "a", "b1", "2330", ORDER_SIDE_BUY, 1000, 20251208, 20251209);
    settle(db, &cfg, "a", 20251208);
    settle(db, &cfg, "a", 20251209);
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1000000), 0, 0);
    settle(db, &cfg, "a", 20251210); /* before the ex-date */
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1000000), 0, 0);
    ca_ledger_entry_t rows[8];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 8), 0);

    settle(db, &cfg, "a", 20251211); /* ex-date: receivable, nothing else moves */
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1000000), 0, TWD(5000));
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 8), 1);
    T_ASSERT(strcmp(rows[0].status, CA_STATUS_APPLIED) == 0);
    T_ASSERT(!rows[0].needs_review);
    T_ASSERT_EQ_I64(rows[0].shares_held, 1000);
    T_ASSERT_EQ_I64(rows[0].shares_after, 1000);
    T_ASSERT_EQ_I64(rows[0].cash_entitlement_scaled, TWD(5000)); /* 5,000.012 truncated */
    T_ASSERT_EQ_I64(rows[0].cash_per_share_e12, E12(5, 12000000));
    T_ASSERT_EQ_I64(rows[0].payment_date, 20260108);
    T_ASSERT_EQ_I64(rows[0].paid_on, 0);
    T_ASSERT_EQ_I64(rows[0].average_cost_before_scaled, TWD(1000));
    T_ASSERT_EQ_I64(rows[0].average_cost_after_scaled, TWD(1000));

    settle(db, &cfg, "a", 20251211); /* same date again: no change */
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1000000), 0, TWD(5000));
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 8), 1);

    settle(db, &cfg, "a", 20251212); /* between ex-date and payment */
    settle(db, &cfg, "a", 20260107);
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1000000), 0, TWD(5000));

    settle(db, &cfg, "a", 20260108); /* payment date */
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1005000), 0, 0);
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 8), 1);
    T_ASSERT_EQ_I64(rows[0].paid_on, 20260108);
    T_ASSERT_EQ_I64(rows[0].cash_credited_scaled, TWD(5000));

    settle(db, &cfg, "a", 20260108); /* again, and after: paid once */
    settle(db, &cfg, "a", 20260109);
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1005000), 0, 0);

    /* A crash after the events were applied but before progress was
     * saved: the window is evaluated again, nothing is applied twice. */
    T_ASSERT(sqlite3_exec(db, "UPDATE corporate_action_progress SET last_applied_date = 20251210;", NULL, NULL,
                          NULL) == SQLITE_OK);
    settle(db, &cfg, "a", 20260109);
    expect_state(db, "a", "2330", 1000, TWD(1000), TWD(1005000), 0, 0);
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 8), 1);
    sqlite3_close(db);
}

/* A per-share amount with more than four decimals is exact: 300,000
 * shares x 5.000012 = 1,500,003.6 -> NT$1,500,003 (5.0000 would give
 * 1,500,000). */
static void test_more_than_four_decimals_is_exact(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", TWD(1)) == ACCOUNT_OK);
    const long long days[] = {20251210, 20251211};
    seed_bars(db, "2330", "TWSE", days, 2, TWD(1000));
    ev_spec_t ev = cash_event("e", "2330", 20251211, E12(5, 12000000), 20251211);
    insert_event(db, &ev);
    set_position(db, "a", "2330", "TWSE", 300000, TWD(1000));
    settle(db, &cfg, "a", 20251211); /* ex-date and payment date at once */
    T_ASSERT_EQ_I64(cash_of(db, "a"), TWD(1) + TWD(1500003));
    T_ASSERT_EQ_I64(receivable_of(db, "a"), 0);
    sqlite3_close(db);
}

/* Entitlement is decided by the holdings at the previous close: a buy
 * filled on the ex-date is not entitled, a sell filled on the ex-date
 * (placed the day before) is. */
static void test_entitlement_timing(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "buyer", "pw", TWD(2000000)) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "seller", "pw", TWD(2000000)) == ACCOUNT_OK);
    const long long days[] = {20251208, 20251209, 20251210, 20251211, 20251212};
    seed_bars(db, "2330", "TWSE", days, 5, TWD(1000));
    ev_spec_t ev = cash_event("e", "2330", 20251211, E12(5, 0), 20251212);
    insert_event(db, &ev);

    /* seller holds from 12-09 and sells with an order placed on 12-10. */
    place(db, &cfg, "seller", "s-b", "2330", ORDER_SIDE_BUY, 1000, 20251208, 20251209);
    settle(db, &cfg, "seller", 20251209);
    settle(db, &cfg, "seller", 20251210);
    place(db, &cfg, "seller", "s-s", "2330", ORDER_SIDE_SELL, 1000, 20251210, 20251211);
    /* buyer places a buy on 12-10 that fills on the ex-date. */
    settle(db, &cfg, "buyer", 20251210);
    place(db, &cfg, "buyer", "b-b", "2330", ORDER_SIDE_BUY, 1000, 20251210, 20251211);

    settle(db, &cfg, "seller", 20251211);
    settle(db, &cfg, "buyer", 20251211);

    ca_ledger_entry_t rows[4];
    T_ASSERT_EQ_I64(ledger_rows(db, "buyer", rows, 4), 0);
    T_ASSERT_EQ_I64(pos_of(db, "buyer", "2330", "TWSE").shares, 1000);
    T_ASSERT_EQ_I64(receivable_of(db, "buyer"), 0);

    T_ASSERT_EQ_I64(ledger_rows(db, "seller", rows, 4), 1);
    T_ASSERT_EQ_I64(rows[0].shares_held, 1000);
    T_ASSERT_EQ_I64(pos_of(db, "seller", "2330", "TWSE").shares, 0); /* sold, still entitled */
    T_ASSERT_EQ_I64(receivable_of(db, "seller"), TWD(5000));
    T_ASSERT_EQ_I64(cash_of(db, "seller"), TWD(2000000)); /* bought and sold at 1000, no fees */
    T_ASSERT_EQ_I64(realized_of(db, "seller"), 0);

    settle(db, &cfg, "seller", 20251212);
    settle(db, &cfg, "buyer", 20251212);
    T_ASSERT_EQ_I64(cash_of(db, "seller"), TWD(2005000));
    T_ASSERT_EQ_I64(cash_of(db, "buyer"), TWD(1000000));
    sqlite3_close(db);
}

/* Settling one account never applies or pays anything for another; a
 * market-scoped settle only applies that market's events. */
static void test_accounts_and_markets_are_independent(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "x", "pw", TWD(100)) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "y", "pw", TWD(100)) == ACCOUNT_OK);
    const long long days[] = {20251210, 20251211};
    seed_bars(db, "2330", "TWSE", days, 2, TWD(1000));
    seed_bars(db, "6488", "TPEX", days, 2, TWD(500));
    ev_spec_t ev = cash_event("twse", "2330", 20251211, E12(1, 0), 20251211);
    insert_event(db, &ev);
    ev_spec_t ev2 = cash_event("tpex", "6488", 20251211, E12(2, 0), 20251211);
    ev2.market = "TPEX";
    insert_event(db, &ev2);
    set_position(db, "x", "2330", "TWSE", 1000, TWD(1000));
    set_position(db, "y", "2330", "TWSE", 1000, TWD(1000));
    set_position(db, "x", "6488", "TPEX", 1000, TWD(500));

    settle(db, &cfg, "x", 20251211);
    T_ASSERT_EQ_I64(cash_of(db, "x"), TWD(100 + 1000 + 2000));
    T_ASSERT_EQ_I64(cash_of(db, "y"), TWD(100));
    ca_ledger_entry_t rows[4];
    T_ASSERT_EQ_I64(ledger_rows(db, "y", rows, 4), 0);
    int64_t last = -1;
    T_ASSERT(corporate_actions_last_applied_date(db, "y", "TWSE", &last));
    T_ASSERT_EQ_I64(last, 0);

    /* y, TPEX only: its TWSE dividend is not touched. */
    settlement_result_t results[4];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TPEX", "y", 20251211, results, 4, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(ledger_rows(db, "y", rows, 4), 0);
    T_ASSERT(corporate_actions_last_applied_date(db, "y", "TPEX", &last));
    T_ASSERT_EQ_I64(last, 20251211);
    T_ASSERT(corporate_actions_last_applied_date(db, "y", "TWSE", &last));
    T_ASSERT_EQ_I64(last, 0);
    settle(db, &cfg, "y", 20251211);
    T_ASSERT_EQ_I64(cash_of(db, "y"), TWD(1100));
    T_ASSERT_EQ_I64(cash_of(db, "x"), TWD(3100));
    sqlite3_close(db);
}

/* Skipped settlement dates: everything with an ex-date in between is
 * applied, in date order (the stock dividend first, so the later cash
 * dividend is paid on 1,100 shares, not 1,000). */
static void test_skipped_dates_are_caught_up_in_order(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20260301, 20260302, 20260303, 20260304};
    seed_bars(db, "1101", "TWSE", days, 4, TWD(40));
    /* Inserted out of order on purpose. */
    ev_spec_t cash = cash_event("c", "1101", 20260303, E12(1, 0), 20260303);
    insert_event(db, &cash);
    ev_spec_t stock = stock_event("s", "1101", 20260302, E12(0, 100000000000)); /* 0.1 */
    insert_event(db, &stock);
    set_position(db, "a", "1101", "TWSE", 1000, TWD(40));
    settle(db, &cfg, "a", 20260301);
    settle(db, &cfg, "a", 20260304); /* 03-02 and 03-03 were never settled */

    expect_state(db, "a", "1101", 1100, 363636, TWD(1100), 0, 0); /* 40,000 / 1,100 = 36.3636 */
    ca_ledger_entry_t rows[4];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 4), 2);
    T_ASSERT(strcmp(rows[0].event_id, "s") == 0 && rows[0].applied_on == 20260304);
    T_ASSERT(strcmp(rows[1].event_id, "c") == 0 && rows[1].shares_held == 1100);
    T_ASSERT_EQ_I64(rows[1].paid_on, 20260304);
    sqlite3_close(db);
}

/* Rule b with a dropped fraction: 1,234 shares x 0.102345678901 = 126
 * new shares + 0.294567763834 dropped; cost 123,400 carried over. */
static void test_stock_dividend_fraction(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", TWD(10)) == ACCOUNT_OK);
    const long long days[] = {20251203, 20251204, 20251205};
    seed_bars(db, "8431", "TWSE", days, 3, TWD(100));
    ev_spec_t ev = stock_event("sd", "8431", 20251204, E12(0, 102345678901));
    insert_event(db, &ev);
    set_position(db, "a", "8431", "TWSE", 1234, TWD(100));

    settle(db, &cfg, "a", 20251203);
    expect_state(db, "a", "8431", 1234, TWD(100), TWD(10), 0, 0);
    settle(db, &cfg, "a", 20251204);
    expect_state(db, "a", "8431", 1360, 907353, TWD(10), 0, 0);
    settle(db, &cfg, "a", 20251205);
    settle(db, &cfg, "a", 20251204);
    expect_state(db, "a", "8431", 1360, 907353, TWD(10), 0, 0);

    ca_ledger_entry_t rows[2];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 2), 1);
    T_ASSERT(strcmp(rows[0].status, CA_STATUS_APPLIED) == 0);
    T_ASSERT_EQ_I64(rows[0].shares_held, 1234);
    T_ASSERT_EQ_I64(rows[0].shares_after, 1360);
    T_ASSERT_EQ_I64(rows[0].fractional_shares_dropped_e12, 294567763834);
    T_ASSERT_EQ_I64(rows[0].cost_basis_before_scaled, TWD(123400));
    T_ASSERT_EQ_I64(rows[0].cost_basis_after_scaled, 1360LL * 907353); /* 123,400.008: rounding residue */
    T_ASSERT_EQ_I64(rows[0].cash_entitlement_scaled, 0);
    sqlite3_close(db);
}

/* Rule c: cash on the shares held before the event (2,000 x 2.5), plus
 * 2,000 x 0.05 = 100 shares; one row, no double counting. */
static void test_cash_and_stock_dividend(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20260709, 20260710, 20260810, 20260811};
    seed_bars(db, "6762", "TWSE", days, 4, TWD(50));
    ev_spec_t ev = {"cs", "TWSE", "6762", "cash_and_stock_dividend", 20260710, E12(2, 500000000000),
                    E12(0, 50000000000), NUL_I64, NUL_I64, 20260811, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &ev);
    set_position(db, "a", "6762", "TWSE", 2000, TWD(50));

    settle(db, &cfg, "a", 20260709);
    expect_state(db, "a", "6762", 2000, TWD(50), 0, 0, 0);
    settle(db, &cfg, "a", 20260710);
    expect_state(db, "a", "6762", 2100, 476190, 0, 0, TWD(5000));
    settle(db, &cfg, "a", 20260810);
    expect_state(db, "a", "6762", 2100, 476190, 0, 0, TWD(5000));
    settle(db, &cfg, "a", 20260811);
    expect_state(db, "a", "6762", 2100, 476190, TWD(5000), 0, 0);
    settle(db, &cfg, "a", 20260811);
    expect_state(db, "a", "6762", 2100, 476190, TWD(5000), 0, 0);
    ca_ledger_entry_t rows[2];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 2), 1);
    T_ASSERT_EQ_I64(rows[0].shares_after - rows[0].shares_held, 100);
    sqlite3_close(db);
}

/* Rule d: capital reduction with cash returned, without cash, and with
 * an empty payment date; par-value change. */
static void test_capital_reduction_and_par_value_change(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20251205, 20251208, 20251218, 20251219, 20251222};
    seed_bars(db, "8103", "TWSE", days, 5, TWD(20));
    seed_bars(db, "3593", "TWSE", days, 5, TWD(100));
    seed_bars(db, "3152", "TWSE", days, 5, TWD(30));
    seed_bars(db, "7780", "TWSE", days, 5, TWD(500));
    /* 8103: 0.85 new shares per share, NT$1.5 back per share, paid 12-19. */
    ev_spec_t red = {"red", "TWSE", "8103", "capital_reduction", 20251208, NUL_I64, NUL_I64, E12(0, 850000000000),
                     E12(1, 500000000000), 20251219, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &red);
    /* 3593: ratio 0.599999987654, no cash back. */
    ev_spec_t red0 = {"red0", "TWSE", "3593", "capital_reduction", 20251208, NUL_I64, NUL_I64,
                      E12(0, 599999987654), E12(0, 0), NUL_I64, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &red0);
    /* 3152: cash back with no known payment date (README: do not invent one). */
    ev_spec_t red3152 = {"r3152", "TWSE", "3152", "capital_reduction", 20251208, NUL_I64, NUL_I64,
                         E12(0, 565123450000), E12(4, 346123450000), NUL_I64, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &red3152);
    /* 7780: par value NT$10 -> NT$1, ten new shares per share. */
    ev_spec_t par = {"par", "TWSE", "7780", "par_value_change", 20251208, NUL_I64, NUL_I64, E12(10, 0), NUL_I64,
                     NUL_I64, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &par);
    set_position(db, "a", "8103", "TWSE", 1000, TWD(20));
    set_position(db, "a", "3593", "TWSE", 1001, TWD(100));
    set_position(db, "a", "3152", "TWSE", 1000, TWD(30));
    set_position(db, "a", "7780", "TWSE", 1000, TWD(500));

    settle(db, &cfg, "a", 20251205);
    expect_state(db, "a", "8103", 1000, TWD(20), 0, 0, 0);
    settle(db, &cfg, "a", 20251208);
    /* cost 20,000 - 1,500 = 18,500 over 850 shares = 21.7647; receivable
     * 1,500 + 4,346 (3152: 1,000 x 4.34612345 truncated). */
    expect_state(db, "a", "8103", 850, 217647, 0, 0, TWD(1500 + 4346));
    expect_state(db, "a", "3593", 600, 1668333, 0, 0, TWD(5846)); /* 100,100 / 600 */
    expect_state(db, "a", "3152", 565, 454053, 0, 0, TWD(5846)); /* (30,000 - 4,346) / 565 */
    expect_state(db, "a", "7780", 10000, TWD(50), 0, 0, TWD(5846));
    settle(db, &cfg, "a", 20251218);
    expect_state(db, "a", "8103", 850, 217647, 0, 0, TWD(5846));
    settle(db, &cfg, "a", 20251219);
    expect_state(db, "a", "8103", 850, 217647, TWD(1500), 0, TWD(4346));
    settle(db, &cfg, "a", 20251222);
    expect_state(db, "a", "8103", 850, 217647, TWD(1500), 0, TWD(4346)); /* 3152 never paid */

    ca_ledger_entry_t rows[8];
    int n = ledger_rows(db, "a", rows, 8);
    T_ASSERT_EQ_I64(n, 4);
    for (int i = 0; i < n; i++) {
        T_ASSERT(strcmp(rows[i].status, CA_STATUS_APPLIED) == 0);
        if (strcmp(rows[i].event_id, "red0") == 0) T_ASSERT_EQ_I64(rows[i].fractional_shares_dropped_e12, 599987641654);
        if (strcmp(rows[i].event_id, "r3152") == 0) {
            T_ASSERT(rows[i].needs_review); /* cash that can never be credited */
            T_ASSERT_EQ_I64(rows[i].payment_date, 0);
            T_ASSERT_EQ_I64(rows[i].paid_on, 0);
        }
        if (strcmp(rows[i].event_id, "red") == 0) {
            T_ASSERT_EQ_I64(rows[i].cost_basis_before_scaled - rows[i].cash_entitlement_scaled, TWD(18500));
            T_ASSERT_EQ_I64(rows[i].paid_on, 20251219);
        }
    }
    sqlite3_close(db);
}

/* Rule e: the old position becomes the target; cost carried; merged with
 * an existing target position; a same-day dividend on the target is not
 * paid on the converted shares; no target prices -> unhandled. */
static void test_share_conversion(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "b", "pw", 0) == ACCOUNT_OK);
    const long long old_days[] = {20260921, 20260922};
    const long long new_days[] = {20260921, 20260922, 20261001, 20261002};
    seed_bars(db, "8183", "TPEX", old_days, 2, TWD(30));
    seed_bars(db, "6191", "TWSE", new_days, 4, TWD(80));
    seed_bars(db, "4130", "TPEX", old_days, 2, TWD(10));
    ev_spec_t conv = {"conv", "TPEX", "8183", "share_conversion", 20261001, NUL_I64, NUL_I64, E12(0, 342000000000),
                      NUL_I64, NUL_I64, "TWSE", "6191", NUL_I64, NUL_I64};
    insert_event(db, &conv);
    ev_spec_t div = cash_event("div6191", "6191", 20261001, E12(1, 0), 20261002);
    insert_event(db, &div);
    ev_spec_t noprice = {"conv2", "TPEX", "4130", "share_conversion", 20261001, NUL_I64, NUL_I64,
                         E12(0, 909000000000), NUL_I64, NUL_I64, "TPEX", "1799", NUL_I64, NUL_I64};
    insert_event(db, &noprice);
    set_position(db, "a", "8183", "TPEX", 1000, TWD(30));
    set_position(db, "a", "4130", "TPEX", 1000, TWD(10));
    set_position(db, "b", "8183", "TPEX", 1000, TWD(30));
    set_position(db, "b", "6191", "TWSE", 1000, TWD(80));

    settle(db, &cfg, "a", 20260922);
    settle(db, &cfg, "b", 20260922);
    T_ASSERT_EQ_I64(pos_of(db, "a", "8183", "TPEX").shares, 1000);
    settle(db, &cfg, "a", 20261001);
    settle(db, &cfg, "b", 20261001);

    /* a: 1,000 x 0.342 = 342 shares of 6191 at 30,000 / 342 = 87.7193. */
    T_ASSERT_EQ_I64(pos_of(db, "a", "8183", "TPEX").shares, 0);
    position_t p = pos_of(db, "a", "6191", "TWSE");
    T_ASSERT_EQ_I64(p.shares, 342);
    T_ASSERT_EQ_I64(p.average_cost_scaled, 877193);
    /* b: merged with its 1,000 shares at 80: 110,000 / 1,342 = 81.9672. */
    p = pos_of(db, "b", "6191", "TWSE");
    T_ASSERT_EQ_I64(p.shares, 1342);
    T_ASSERT_EQ_I64(p.average_cost_scaled, 819672);
    /* Same-day 6191 dividend: only b's 1,000 pre-existing shares. */
    T_ASSERT_EQ_I64(receivable_of(db, "a"), 0);
    T_ASSERT_EQ_I64(receivable_of(db, "b"), TWD(1000));
    T_ASSERT_EQ_I64(realized_of(db, "a"), 0);
    T_ASSERT_EQ_I64(realized_of(db, "b"), 0);

    /* 4130 -> 1799 has no prices in the bank: recorded, flagged, untouched. */
    T_ASSERT_EQ_I64(pos_of(db, "a", "4130", "TPEX").shares, 1000);
    ca_ledger_entry_t rows[4];
    int n = ledger_rows(db, "a", rows, 4);
    T_ASSERT_EQ_I64(n, 2);
    bool saw_conv = false, saw_noprice = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(rows[i].event_id, "conv") == 0) {
            saw_conv = true;
            T_ASSERT(strcmp(rows[i].status, CA_STATUS_APPLIED) == 0);
            T_ASSERT(strcmp(rows[i].new_ticker, "6191") == 0 && strcmp(rows[i].new_market, "TWSE") == 0);
            T_ASSERT_EQ_I64(rows[i].new_shares, 342);
            T_ASSERT_EQ_I64(rows[i].shares_after, 0);
            T_ASSERT_EQ_I64(rows[i].cost_basis_before_scaled, TWD(30000));
        } else if (strcmp(rows[i].event_id, "conv2") == 0) {
            saw_noprice = true;
            T_ASSERT(strcmp(rows[i].status, CA_STATUS_UNHANDLED_NO_TARGET_PRICES) == 0);
            T_ASSERT(rows[i].needs_review);
            T_ASSERT_EQ_I64(rows[i].shares_after, 1000);
            T_ASSERT_EQ_I64(rows[i].new_shares, 0);
        }
    }
    T_ASSERT(saw_conv && saw_noprice);
    sqlite3_close(db);
}

/* Section 4: events the bank does not handle are recorded with a status
 * that says so, change nothing, and are listed by needs_review. */
static void test_unhandled_events_are_recorded(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20260709, 20260710, 20260807};
    const char *tickers[] = {"3004", "2726", "8112", "5519", "9999"};
    for (int i = 0; i < 5; i++) {
        seed_bars(db, tickers[i], "TWSE", days, 3, TWD(10));
        set_position(db, "a", tickers[i], "TWSE", 1000, TWD(10));
    }
    ev_spec_t empty_ratio = stock_event("u-null", "3004", 20260710, NUL_I64);
    empty_ratio.cash_e12 = NUL_I64;
    insert_event(db, &empty_ratio);
    ev_spec_t zero = stock_event("u-zero", "2726", 20260710, E12(0, 0));
    insert_event(db, &zero);
    ev_spec_t partial = {"u-part", "TWSE", "8112", "cash_and_stock_dividend", 20260710, E12(3, 800123450000),
                         NUL_I64, NUL_I64, NUL_I64, 20260807, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &partial);
    ev_spec_t both_empty = {"u-both", "TWSE", "5519", "cash_and_stock_dividend", 20260710, NUL_I64, NUL_I64,
                            NUL_I64, NUL_I64, NUL_I64, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &both_empty);
    ev_spec_t unknown = {"u-type", "TWSE", "9999", "rights_issue", 20260710, NUL_I64, NUL_I64, NUL_I64, NUL_I64,
                         NUL_I64, NULL, NULL, NUL_I64, NUL_I64};
    insert_event(db, &unknown);

    settle(db, &cfg, "a", 20260710);
    ca_ledger_entry_t rows[8];
    int n = ledger_rows(db, "a", rows, 8);
    T_ASSERT_EQ_I64(n, 5);
    for (int i = 0; i < n; i++) {
        T_ASSERT(rows[i].needs_review);
        T_ASSERT_EQ_I64(rows[i].shares_after, rows[i].shares_held);
        T_ASSERT(rows[i].note[0] != '\0');
        const char *id = rows[i].event_id, *st = rows[i].status;
        if (strcmp(id, "u-null") == 0) T_ASSERT(strcmp(st, CA_STATUS_UNHANDLED_MISSING_FIELD) == 0);
        if (strcmp(id, "u-zero") == 0) T_ASSERT(strcmp(st, CA_STATUS_UNHANDLED_ZERO_ENTITLEMENT) == 0);
        if (strcmp(id, "u-both") == 0) T_ASSERT(strcmp(st, CA_STATUS_UNHANDLED_MISSING_FIELD) == 0);
        if (strcmp(id, "u-type") == 0) T_ASSERT(strcmp(st, CA_STATUS_UNHANDLED_UNKNOWN_TYPE) == 0);
        if (strcmp(id, "u-part") == 0) {
            /* The known cash part is applied; the empty stock part is not. */
            T_ASSERT(strcmp(st, CA_STATUS_PARTIAL_MISSING_FIELD) == 0);
            T_ASSERT_EQ_I64(rows[i].cash_entitlement_scaled, TWD(3800));
        } else {
            T_ASSERT_EQ_I64(rows[i].cash_entitlement_scaled, 0);
        }
    }
    for (int i = 0; i < 5; i++) {
        position_t p = pos_of(db, "a", tickers[i], "TWSE");
        T_ASSERT_EQ_I64(p.shares, 1000);
        T_ASSERT_EQ_I64(p.average_cost_scaled, TWD(10));
    }
    int64_t flagged = 0;
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM corporate_action_ledger WHERE needs_review = 1;", -1, &stmt,
                                NULL) == SQLITE_OK);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    flagged = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    T_ASSERT_EQ_I64(flagged, 5);
    settle(db, &cfg, "a", 20260807);
    T_ASSERT_EQ_I64(cash_of(db, "a"), TWD(3800));
    sqlite3_close(db);
}

/* A payment date after the last date of market data is never credited,
 * even by a settle called for a later date; the receivable stays. */
static void test_payment_after_data_end_stays_receivable(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20261121, 20261124, 20261126};
    seed_bars(db, "6655", "TWSE", days, 3, TWD(100));
    ev_spec_t ev = cash_event("late", "6655", 20261124, E12(2, 600000000000), 20261217);
    insert_event(db, &ev);
    set_position(db, "a", "6655", "TWSE", 1000, TWD(100));
    settle(db, &cfg, "a", 20261124);
    settle(db, &cfg, "a", 20261126);
    T_ASSERT_EQ_I64(receivable_of(db, "a"), TWD(2600));
    settle(db, &cfg, "a", 20261231); /* past the data and the payment date */
    T_ASSERT_EQ_I64(cash_of(db, "a"), 0);
    T_ASSERT_EQ_I64(receivable_of(db, "a"), TWD(2600));
    ca_ledger_entry_t rows[2];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 2), 1);
    T_ASSERT_EQ_I64(rows[0].paid_on, 0);
    T_ASSERT(strstr(rows[0].note, "after the last market-data date") != NULL);
    sqlite3_close(db);
}

/* A final amount announced after the ex-date: the agent view shows the
 * indicative amount until the account has settled past the announcement;
 * the bank pays the final amount. */
static void test_indicative_amount_until_announced(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    const long long days[] = {20260715, 20260729, 20260730, 20260818};
    seed_bars(db, "9998", "TWSE", days, 4, TWD(1000));
    ev_spec_t ev = cash_event("ind", "9998", 20260715, E12(15, 456789610000), 20260818);
    ev.indicative_e12 = E12(15, 123456000000);
    ev.announced_date = 20260729;
    insert_event(db, &ev);
    set_position(db, "a", "9998", "TWSE", 1000, TWD(1000));
    ca_ledger_entry_t rows[2];
    int n = 0;

    settle(db, &cfg, "a", 20260715);
    T_ASSERT_EQ_I64(receivable_of(db, "a"), TWD(15123));
    T_ASSERT(corporate_actions_list_for_agent(db, "a", rows, 2, &n) && n == 1);
    T_ASSERT(rows[0].amount_is_indicative);
    T_ASSERT_EQ_I64(rows[0].cash_entitlement_scaled, TWD(15123));
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 2), 1);
    T_ASSERT_EQ_I64(rows[0].cash_entitlement_scaled, TWD(15456)); /* stored: final */

    settle(db, &cfg, "a", 20260729); /* announced after that day's close */
    T_ASSERT_EQ_I64(receivable_of(db, "a"), TWD(15123));
    settle(db, &cfg, "a", 20260730);
    T_ASSERT_EQ_I64(receivable_of(db, "a"), TWD(15456));
    T_ASSERT(corporate_actions_list_for_agent(db, "a", rows, 2, &n) && n == 1);
    T_ASSERT(!rows[0].amount_is_indicative);
    settle(db, &cfg, "a", 20260818);
    T_ASSERT_EQ_I64(cash_of(db, "a"), TWD(15456));
    T_ASSERT_EQ_I64(receivable_of(db, "a"), 0);
    sqlite3_close(db);
}

/* A bank database from before corporate actions: the account already has
 * settled orders. Events up to its last decided settlement date are not
 * applied (holdings then are unknown); later ones are. With an empty
 * corporate_actions table no progress is recorded at all, so seeding the
 * table later cannot be skipped over silently. */
static void test_existing_account_starts_after_last_settlement(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", TWD(100000)) == ACCOUNT_OK);
    const long long days[] = {20260105, 20260106, 20260107, 20260108};
    seed_bars(db, "2002", "TWSE", days, 4, TWD(20));
    place(db, &cfg, "a", "b", "2002", ORDER_SIDE_BUY, 1000, 20260105, 20260106);
    settle(db, &cfg, "a", 20260106); /* table empty: nothing tracked */
    int64_t last = -1;
    T_ASSERT(corporate_actions_last_applied_date(db, "a", "TWSE", &last));
    T_ASSERT_EQ_I64(last, 0);

    ev_spec_t old = cash_event("old", "2002", 20260106, E12(1, 0), 20260108);
    insert_event(db, &old);
    ev_spec_t newer = cash_event("new", "2002", 20260107, E12(2, 0), 20260108);
    insert_event(db, &newer);
    settle(db, &cfg, "a", 20260108);
    ca_ledger_entry_t rows[4];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 4), 1);
    T_ASSERT(strcmp(rows[0].event_id, "new") == 0);
    T_ASSERT_EQ_I64(cash_of(db, "a"), TWD(100000 - 20000 + 2000));
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT tracking_started_after FROM corporate_action_progress;", -1, &stmt, NULL) ==
             SQLITE_OK);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    T_ASSERT_EQ_I64(sqlite3_column_int64(stmt, 0), 20260106);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

/* Full sequence with the default fees: buy 1,000 @ 100, stock dividend
 * 0.1, sell 500 @ 95, cash dividend 2.0 on the remaining 600, sell 600 @
 * 90. Cash must equal the starting cash plus every trade's net cash and
 * every dividend credited, to the scaled unit; realized P&L must equal
 * net proceeds - shares sold x average cost after the stock dividend.
 *
 *   buy:  gross 100,000 + commission 143 (142.5 half-up) = 100,143
 *         average 100.1430
 *   stock dividend: 1,100 shares, average 100,143 / 1,100 = 91.0391
 *         (91.039090.. half-up; 1,100 x 91.0391 = 100,143.01)
 *   sell 500 @ 95: 47,500 - commission 68 - tax 143 = 47,289
 *         realized 47,289 - 500 x 91.0391 = +1,769.45
 *   cash dividend 2.0 x 600 = 1,200
 *   sell 600 @ 90: 54,000 - 77 - 162 = 53,761
 *         realized 53,761 - 600 x 91.0391 = -862.46
 *   cash  1,000,000 - 100,143 + 47,289 + 1,200 + 53,761 = 1,002,107
 *   realized total +906.99. Cash gain 2,107 = realized 906.99 +
 *   dividend 1,200 + 0.01 (the stock dividend's rounding residue: the
 *   cost carried was 100,143.00, the stored average implies 100,143.01). */
static void test_full_sequence_cash_consistency(void) {
    trading_config_t cfg;
    trading_config_default(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", TWD(1000000)) == ACCOUNT_OK);
    test_seed_bar(db, "2603", "TWSE", 20260401, TWD(100), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260402, TWD(100), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260403, TWD(96), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260406, TWD(95), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260407, TWD(93), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260408, TWD(91), 0, 0);
    test_seed_bar(db, "2603", "TWSE", 20260409, TWD(90), 0, 0);
    ev_spec_t sd = stock_event("sd", "2603", 20260403, E12(0, 100000000000));
    insert_event(db, &sd);
    ev_spec_t cd = cash_event("cd", "2603", 20260407, E12(2, 0), 20260408);
    insert_event(db, &cd);

    place(db, &cfg, "a", "buy", "2603", ORDER_SIDE_BUY, 1000, 20260401, 20260402);
    settle(db, &cfg, "a", 20260401);
    settle(db, &cfg, "a", 20260402);
    expect_state(db, "a", "2603", 1000, 1001430, TWD(1000000 - 100143), 0, 0);
    settle(db, &cfg, "a", 20260403);
    expect_state(db, "a", "2603", 1100, 910391, TWD(1000000 - 100143), 0, 0);
    place(db, &cfg, "a", "sell1", "2603", ORDER_SIDE_SELL, 500, 20260403, 20260406);
    settle(db, &cfg, "a", 20260406);
    expect_state(db, "a", "2603", 600, 910391, TWD(1000000 - 100143 + 47289), 17694500, 0);
    settle(db, &cfg, "a", 20260407);
    expect_state(db, "a", "2603", 600, 910391, TWD(947146), 17694500, TWD(1200));
    settle(db, &cfg, "a", 20260408);
    expect_state(db, "a", "2603", 600, 910391, TWD(948346), 17694500, 0);
    place(db, &cfg, "a", "sell2", "2603", ORDER_SIDE_SELL, 600, 20260408, 20260409);
    settle(db, &cfg, "a", 20260409);
    expect_state(db, "a", "2603", 0, 0, TWD(1002107), 17694500 - 8624600, 0);
    T_ASSERT_EQ_I64(realized_of(db, "a"), 9069900); /* +906.99 */

    /* Cash = start + sum(trades.net_cash_delta) + sum(dividends credited). */
    trade_t trades[8];
    int nt = 0;
    T_ASSERT(ledger_list_trades_by_account(db, "a", trades, 8, &nt));
    T_ASSERT_EQ_I64(nt, 3);
    int64_t flows = 0, realized = 0;
    for (int i = 0; i < nt; i++) {
        flows += trades[i].net_cash_delta_scaled;
        realized += trades[i].realized_pnl_delta_scaled;
    }
    ca_ledger_entry_t rows[4];
    int nr = ledger_rows(db, "a", rows, 4);
    T_ASSERT_EQ_I64(nr, 2);
    for (int i = 0; i < nr; i++) flows += rows[i].cash_credited_scaled;
    T_ASSERT_EQ_I64(cash_of(db, "a"), TWD(1000000) + flows);
    T_ASSERT_EQ_I64(realized, realized_of(db, "a")); /* no realized P&L outside trades */
    sqlite3_close(db);
}

/* A run the broker refuses for capacity applies no corporate action. */
static void test_refused_settlement_applies_nothing(void) {
    trading_config_t cfg;
    free_config(&cfg);
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "a", "pw", 0) == ACCOUNT_OK);
    test_seed_bar(db, "2330", "TWSE", 20251211, TWD(1000), 0, 0);
    ev_spec_t ev = cash_event("e", "2330", 20251211, E12(5, 0), 20251211);
    insert_event(db, &ev);
    set_position(db, "a", "2330", "TWSE", 1000, TWD(1000));
    T_ASSERT(sqlite3_exec(db,
                          "INSERT INTO orders (client_order_id, account_id, ticker, market, side, lot_type, shares, "
                          "trade_date, settlement_date, status, created_at) VALUES "
                          "('o1','a','2330','TWSE','SELL','ROUND',1,20251210,20251211,'PENDING',0),"
                          "('o2','a','2330','TWSE','SELL','ROUND',1,20251209,20251211,'PENDING',0);",
                          NULL, NULL, NULL) == SQLITE_OK);
    settlement_result_t results[1];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, NULL, "a", 20251211, results, 1, &n) == BROKER_ERR_TOO_MANY_ORDERS);
    ca_ledger_entry_t rows[2];
    T_ASSERT_EQ_I64(ledger_rows(db, "a", rows, 2), 0);
    T_ASSERT_EQ_I64(cash_of(db, "a"), 0);
    sqlite3_close(db);
}

int main(void) {
    test_pure_arithmetic();
    test_cash_dividend_lifecycle();
    test_more_than_four_decimals_is_exact();
    test_entitlement_timing();
    test_accounts_and_markets_are_independent();
    test_skipped_dates_are_caught_up_in_order();
    test_stock_dividend_fraction();
    test_cash_and_stock_dividend();
    test_capital_reduction_and_par_value_change();
    test_share_conversion();
    test_unhandled_events_are_recorded();
    test_payment_after_data_end_stays_receivable();
    test_indicative_amount_until_announced();
    test_existing_account_starts_after_last_settlement();
    test_full_sequence_cash_consistency();
    test_refused_settlement_applies_nothing();
    printf("test_corporate_actions: ALL TESTS PASSED\n");
    return 0;
}
