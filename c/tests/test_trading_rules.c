/* setenv()/unsetenv() for the trading_config_from_env() tests. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include <stdlib.h>
#include <string.h>

#include "account.h"
#include "auth.h"
#include "broker.h"
#include "config.h"
#include "ledger.h"
#include "money.h"
#include "order.h"
#include "portfolio.h"
#include "test_helpers.h"

static sqlite3 *setup_db_with_config(trading_config_t *cfg) {
    sqlite3 *db = test_open_db();
    trading_config_default(cfg);
    return db;
}

/* 買進金額超過餘額要拒絕: a BUY order whose gross+fee exceeds available
 * cash must be rejected at fill time, with cash and positions untouched. */
static void test_buy_exceeding_cash_is_rejected(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct1", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "9999", "TWSE", 20260105, 20000LL * MONEY_SCALE, 0, 0); /* $20,000/share */

    order_t order;
    order_validation_result_t ov =
        order_submit(db, &cfg, "acct1", "buy-too-big", "9999", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                     1000, 20260104, 20260105, &order);
    T_ASSERT(ov == ORDER_OK); /* submission-time checks pass; cash is only known at fill time */

    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].rejected);
    T_ASSERT(results[0].reject_reason == ORDER_ERR_INSUFFICIENT_CASH);

    account_t acct;
    T_ASSERT(account_get(db, "acct1", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, 10000000LL * MONEY_SCALE); /* untouched */

    position_t pos;
    T_ASSERT(portfolio_get(db, "acct1", "9999", "TWSE", &pos) == PORTFOLIO_NOT_FOUND);

    sqlite3_close(db);
}

/* 賣出超過持股要拒絕: selling more shares than currently held must be
 * rejected right at submission (shares is known then; price is not). */
static void test_sell_exceeding_holdings_is_rejected(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct2", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "8888", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);

    order_t order;
    order_validation_result_t ov =
        order_submit(db, &cfg, "acct2", "sell-no-shares", "8888", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND,
                     1000, 20260104, 20260105, &order);
    T_ASSERT(ov == ORDER_ERR_INSUFFICIENT_SHARES);

    sqlite3_close(db);
}

/* 同一訂單不可重複成交 (and crash-restart safety): calling
 * ledger_execute_fill twice on the same order_id must only ever book one
 * trade and deduct cash once. */
static void test_duplicate_fill_is_prevented(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct3", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "7777", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);

    order_t order;
    T_ASSERT(order_submit(db, &cfg, "acct3", "buy-once", "7777", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                           1000, 20260104, 20260105, &order) == ORDER_OK);

    trade_t trade;
    order_validation_result_t reason;
    ledger_fill_outcome_t rc1 = ledger_execute_fill(db, &cfg, order.order_id, 100LL * MONEY_SCALE, &trade, &reason);
    T_ASSERT(rc1 == LEDGER_FILLED);

    account_t acct_after_first;
    T_ASSERT(account_get(db, "acct3", &acct_after_first) == ACCOUNT_OK);

    /* Simulate a retried settlement run (e.g. after a crash/restart)
     * attempting to fill the same order again. */
    ledger_fill_outcome_t rc2 = ledger_execute_fill(db, &cfg, order.order_id, 100LL * MONEY_SCALE, &trade, &reason);
    T_ASSERT(rc2 == LEDGER_ALREADY_PROCESSED);

    account_t acct_after_second;
    T_ASSERT(account_get(db, "acct3", &acct_after_second) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct_after_first.cash_balance_scaled, acct_after_second.cash_balance_scaled);

    sqlite3_stmt *stmt = NULL;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM trades WHERE order_id = ?;", -1, &stmt, NULL);
    sqlite3_bind_int64(stmt, 1, order.order_id);
    sqlite3_step(stmt);
    int64_t trade_count = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    T_ASSERT_EQ_I64(trade_count, 1);

    sqlite3_close(db);
}

/* 多筆訂單不能產生負現金: two BUY orders on different tickers, each
 * individually affordable but not both together, must settle so that the
 * first (lower order_id) fills and the second is rejected for
 * insufficient cash -- cash must never go negative. */
static void test_multiple_orders_never_produce_negative_cash(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct4", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "AAAA", "TWSE", 20260105, 6000LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "BBBB", "TWSE", 20260105, 6000LL * MONEY_SCALE, 0, 0);

    order_t order_a, order_b;
    T_ASSERT(order_submit(db, &cfg, "acct4", "buy-a", "AAAA", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000,
                           20260104, 20260105, &order_a) == ORDER_OK);
    T_ASSERT(order_submit(db, &cfg, "acct4", "buy-b", "BBBB", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000,
                           20260104, 20260105, &order_b) == ORDER_OK);
    T_ASSERT(order_a.order_id < order_b.order_id);

    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 2);

    T_ASSERT(results[0].order_id == order_a.order_id);
    T_ASSERT(results[0].filled);
    T_ASSERT(results[1].order_id == order_b.order_id);
    T_ASSERT(results[1].rejected);
    T_ASSERT(results[1].reject_reason == ORDER_ERR_INSUFFICIENT_CASH);

    account_t acct;
    T_ASSERT(account_get(db, "acct4", &acct) == ACCOUNT_OK);
    T_ASSERT(acct.cash_balance_scaled >= 0);
    /* gross 6,000,000 + commission round(6,000,000*0.001425=8,550.0 exact) = 6,008,550 */
    int64_t expected_cash = 10000000LL * MONEY_SCALE - (6008550LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, expected_cash);

    position_t pos_b;
    T_ASSERT(portfolio_get(db, "acct4", "BBBB", "TWSE", &pos_b) == PORTFOLIO_NOT_FOUND);

    sqlite3_close(db);
}

/* 已實現/未實現損益計算正確: exact numeric check of average cost,
 * realized PnL on a partial sell, and unrealized PnL on the remainder. */
static void test_realized_and_unrealized_pnl_are_correct(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct5", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "5555", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);  /* buy VWAP $100 */
    test_seed_bar(db, "5555", "TWSE", 20260107, 110LL * MONEY_SCALE, 0, 0);  /* sell VWAP $110 */

    /* Buy 2 board lots (2000 shares) and later sell 1 board lot. Every
     * commission here is above the NT$20 board-lot floor, so the default
     * floors do not change these numbers. */
    order_t buy_order;
    T_ASSERT(order_submit(db, &cfg, "acct5", "buy-5555", "5555", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                           2000, 20260104, 20260105, &buy_order) == ORDER_OK);

    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].filled);

    position_t pos;
    T_ASSERT(portfolio_get(db, "acct5", "5555", "TWSE", &pos) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(pos.shares, 2000);
    /* gross = 2000*100 = 200,000; commission = round_half_up(200,000*0.001425
     * = 285.0 exactly) = 285; average_cost = (200,000 + 285) / 2000 =
     * 100.1425 exactly -> scaled = 1,001,425 */
    T_ASSERT_EQ_I64(pos.average_cost_scaled, 1001425LL);

    /* Sell 1 board lot (1000 shares) two days later (different trade_date
     * => no wash-trade conflict with the buy). */
    order_t sell_order;
    T_ASSERT(order_submit(db, &cfg, "acct5", "sell-5555", "5555", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND,
                           1000, 20260106, 20260107, &sell_order) == ORDER_OK);

    n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260107, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].filled);

    /* gross = 1000*110 = 110,000; commission = round_half_up(110,000*0.001425
     * = 156.75) = 157; tax = round_half_up(110,000*0.003 = 330.0 exactly) = 330;
     * net = 110,000 - 157 - 330 = 109,513
     * cost_basis = 1000 * 100.1425 = 100,142.5
     * realized_pnl = 109,513 - 100,142.5 = 9,370.5 -> scaled = 93,705,000 */
    account_t acct;
    T_ASSERT(account_get(db, "acct5", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.realized_pnl_scaled, 93705000LL);

    T_ASSERT(portfolio_get(db, "acct5", "5555", "TWSE", &pos) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(pos.shares, 1000);
    T_ASSERT_EQ_I64(pos.average_cost_scaled, 1001425LL); /* unchanged by selling */

    /* Unrealized PnL at reference price 110 on the remaining 1000 shares:
     * (110 - 100.1425) * 1000 = 9,857.5 -> scaled = 98,575,000 */
    int64_t upnl;
    T_ASSERT(portfolio_compute_unrealized_pnl(pos.shares, pos.average_cost_scaled, 110LL * MONEY_SCALE, &upnl));
    T_ASSERT_EQ_I64(upnl, 98575000LL);

    sqlite3_close(db);
}

/* 停牌股票不能成交但持股不會消失.
 *
 * Two angles are covered:
 *  (a) The ticker is already suspended on the order's trade_date: blocked
 *      right at submission (ORDER_ERR_TICKER_NOT_TRADABLE), no order row
 *      is even created.
 *  (b) The ticker is fine at submission but goes into a halt by the time
 *      its settlement_date (T+1) arrives: order_submit succeeds (PENDING),
 *      but broker_run_settlement must NOT fill it -- it is left
 *      UNFILLED_NO_VWAP (not executed, not counted) -- instead of
 *      executing against a halted market.
 * In both cases, an existing position must be completely unaffected.
 */
static void test_suspended_ticker_blocks_trade_but_keeps_position(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct6", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "6666", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);

    order_t buy_order;
    T_ASSERT(order_submit(db, &cfg, "acct6", "buy-6666", "6666", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                           1000, 20260104, 20260105, &buy_order) == ORDER_OK);
    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT(results[0].filled);

    position_t pos_before;
    T_ASSERT(portfolio_get(db, "acct6", "6666", "TWSE", &pos_before) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(pos_before.shares, 1000);

    /* (a) Ticker is already suspended on the day the new order would be
     * placed -> rejected at submission, no order row created at all. */
    test_seed_bar(db, "6666", "TWSE", 20260109, 102LL * MONEY_SCALE, /*suspended=*/1, 0);
    order_t blocked_order;
    order_validation_result_t ov =
        order_submit(db, &cfg, "acct6", "sell-6666-blocked", "6666", "TWSE", ORDER_SIDE_SELL,
                     ORDER_LOT_ROUND, 1000, 20260109, 20260110, &blocked_order);
    T_ASSERT(ov == ORDER_ERR_TICKER_NOT_TRADABLE);

    /* (b) Ticker is fine today (trade_date), order is accepted, but goes
     * into a halt by settlement_date -> must not fill. */
    test_seed_bar(db, "6666", "TWSE", 20260108, 101LL * MONEY_SCALE, /*suspended=*/0, 0); /* trade_date is fine */
    order_t sell_order;
    ov = order_submit(db, &cfg, "acct6", "sell-6666-halted-by-settlement", "6666", "TWSE", ORDER_SIDE_SELL,
                       ORDER_LOT_ROUND, 1000, 20260108, 20260109, &sell_order);
    T_ASSERT(ov == ORDER_OK);

    n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260109, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].unfilled_no_vwap); /* blocked by the halt, not executed */
    T_ASSERT(!results[0].filled);
    T_ASSERT(!results[0].rejected);

    position_t pos_after;
    T_ASSERT(portfolio_get(db, "acct6", "6666", "TWSE", &pos_after) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(pos_after.shares, 1000); /* unchanged -- holding survives the halt */
    T_ASSERT_EQ_I64(pos_after.average_cost_scaled, pos_before.average_cost_scaled);

    sqlite3_close(db);
}

/* No duplicate orders, and the same-day buy-then-sell (wash trade) ban. */
static void test_duplicate_order_and_wash_trade_ban(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "acct7", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "4444", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);

    order_t o1, o2;
    T_ASSERT(order_submit(db, &cfg, "acct7", "dup-order", "4444", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                           1000, 20260104, 20260105, &o1) == ORDER_OK);

    /* Same client_order_id, same everything -> idempotent replay, not a new order. */
    order_validation_result_t rc =
        order_submit(db, &cfg, "acct7", "dup-order", "4444", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                     1000, 20260104, 20260105, &o2);
    T_ASSERT(rc == ORDER_OK);
    T_ASSERT_EQ_I64(o1.order_id, o2.order_id);

    /* A second, differently-keyed BUY for the same ticker/day is a
     * same-side duplicate -> rejected by the UNIQUE constraint. */
    order_t o3;
    rc = order_submit(db, &cfg, "acct7", "another-key", "4444", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND,
                       1000, 20260104, 20260105, &o3);
    T_ASSERT(rc == ORDER_ERR_DUPLICATE_ORDER);

    /* Selling the same ticker on the same day (wash trade) is banned. */
    order_t o4;
    rc = order_submit(db, &cfg, "acct7", "wash-sell", "4444", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND,
                       1000, 20260104, 20260105, &o4);
    T_ASSERT(rc == ORDER_ERR_WASH_TRADE_SAME_DAY);

    sqlite3_close(db);
}

/* ---- odd lots ------------------------------------------------------------ */

/* Pure share-count rules: lot type derivation and validation under both
 * settings of allow_odd_lot. */
static void test_share_validation_and_lot_type(void) {
    trading_config_t cfg;
    trading_config_default(&cfg);
    T_ASSERT(cfg.allow_odd_lot);
    T_ASSERT_EQ_I64(cfg.board_lot_size, 1000);

    T_ASSERT(order_lot_type_for_shares(&cfg, 1) == ORDER_LOT_ODD);
    T_ASSERT(order_lot_type_for_shares(&cfg, 999) == ORDER_LOT_ODD);
    T_ASSERT(order_lot_type_for_shares(&cfg, 1000) == ORDER_LOT_ROUND);
    T_ASSERT(order_lot_type_for_shares(&cfg, 1500) == ORDER_LOT_ODD);
    T_ASSERT(order_lot_type_for_shares(&cfg, 2000) == ORDER_LOT_ROUND);

    const int64_t accepted[] = {1, 999, 1000, 1500, 2000, 123457};
    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        T_ASSERT(order_validate_shares(&cfg, accepted[i]) == ORDER_OK);
    }
    T_ASSERT(order_validate_shares(&cfg, 0) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(order_validate_shares(&cfg, -1) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(order_validate_shares(&cfg, -1000) == ORDER_ERR_INVALID_SHARES);

    cfg.allow_odd_lot = false;
    T_ASSERT(order_validate_shares(&cfg, 1) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_validate_shares(&cfg, 999) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_validate_shares(&cfg, 1500) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_validate_shares(&cfg, 1000) == ORDER_OK);
    T_ASSERT(order_validate_shares(&cfg, 3000) == ORDER_OK);
    T_ASSERT(order_validate_shares(&cfg, 0) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(order_validate_shares(&cfg, -1000) == ORDER_ERR_INVALID_SHARES);
}

/* order_submit with allow_odd_lot = true: 1, 999, 1000 and 1500 shares are
 * all accepted and stored as ODD, ODD, ROUND, ODD. The caller's lot_type
 * argument is ignored: passing ORDER_LOT_ROUND for 999 shares (or
 * ORDER_LOT_ODD for 1000) still stores the derived type. */
static void test_odd_lot_orders_accepted_with_derived_lot_type(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "odd1", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    const char *tickers[] = {"O001", "O002", "O003", "O004"};
    const int64_t shares[] = {1, 999, 1000, 1500};
    const order_lot_type_t passed[] = {ORDER_LOT_ROUND, ORDER_LOT_ROUND, ORDER_LOT_ODD, ORDER_LOT_ROUND};
    const order_lot_type_t expected[] = {ORDER_LOT_ODD, ORDER_LOT_ODD, ORDER_LOT_ROUND, ORDER_LOT_ODD};
    for (int i = 0; i < 4; i++) {
        test_seed_bar(db, tickers[i], "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
        char coid[32];
        snprintf(coid, sizeof(coid), "odd-buy-%d", i);
        order_t o;
        T_ASSERT(order_submit(db, &cfg, "odd1", coid, tickers[i], "TWSE", ORDER_SIDE_BUY, passed[i], shares[i],
                              20260104, 20260105, &o) == ORDER_OK);
        T_ASSERT_EQ_I64(o.shares, shares[i]);
        T_ASSERT(o.lot_type == expected[i]);

        order_t reloaded;
        T_ASSERT(order_get(db, o.order_id, "odd1", &reloaded) == ORDER_OK);
        T_ASSERT(reloaded.lot_type == expected[i]);
    }

    /* The lot_type column itself, as persisted. */
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT group_concat(lot_type, ',') FROM "
                                    "(SELECT lot_type FROM orders WHERE account_id='odd1' ORDER BY order_id);",
                                -1, &stmt, NULL) == SQLITE_OK);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    T_ASSERT(strcmp((const char *)sqlite3_column_text(stmt, 0), "ODD,ODD,ROUND,ODD") == 0);
    sqlite3_finalize(stmt);

    /* Zero and negative counts are still rejected, and create no row. */
    order_t bad;
    T_ASSERT(order_submit(db, &cfg, "odd1", "zero", "O001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ODD, 0, 20260106,
                          20260107, &bad) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(order_submit(db, &cfg, "odd1", "neg", "O001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ODD, -5, 20260106,
                          20260107, &bad) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM orders WHERE account_id='odd1';", -1, &stmt, NULL) ==
             SQLITE_OK);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    T_ASSERT_EQ_I64(sqlite3_column_int64(stmt, 0), 4);
    sqlite3_finalize(stmt);

    sqlite3_close(db);
}

/* allow_odd_lot = false restores the board-lot-only rules: non-multiples
 * are rejected with ORDER_ERR_ODD_LOT_UNSUPPORTED, multiples still work. */
static void test_odd_lot_switch_off_restores_board_lot_rule(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    cfg.allow_odd_lot = false;

    T_ASSERT(account_create(db, "odd2", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "P001", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "P002", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);

    order_t o;
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-1", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1, 20260104,
                          20260105, &o) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-999", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 999,
                          20260104, 20260105, &o) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-1500", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1500,
                          20260104, 20260105, &o) == ORDER_ERR_ODD_LOT_UNSUPPORTED);
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-0", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 0, 20260104,
                          20260105, &o) == ORDER_ERR_INVALID_SHARES);
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-neg", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, -1000,
                          20260104, 20260105, &o) == ORDER_ERR_INVALID_SHARES);

    T_ASSERT(order_submit(db, &cfg, "odd2", "off-1000", "P001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000,
                          20260104, 20260105, &o) == ORDER_OK);
    T_ASSERT(o.lot_type == ORDER_LOT_ROUND);
    T_ASSERT(order_submit(db, &cfg, "odd2", "off-2000", "P002", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 2000,
                          20260104, 20260105, &o) == ORDER_OK);
    T_ASSERT(o.lot_type == ORDER_LOT_ROUND);

    sqlite3_close(db);
}

/* Submits a BUY (trade date 20260104, settles 20260105) for a fresh
 * ticker on an existing account and fills it at price_scaled. */
static trade_t fill_buy(sqlite3 *db, const trading_config_t *cfg, const char *acct, const char *ticker,
                        int64_t shares, int64_t price_scaled) {
    test_seed_bar(db, ticker, "TWSE", 20260105, price_scaled, 0, 0);
    char coid[48];
    snprintf(coid, sizeof(coid), "buy-%s", ticker);
    order_t o;
    T_ASSERT(order_submit(db, cfg, acct, coid, ticker, "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, shares, 20260104,
                          20260105, &o) == ORDER_OK);
    trade_t t;
    order_validation_result_t reason = ORDER_OK;
    T_ASSERT(ledger_execute_fill(db, cfg, o.order_id, price_scaled, &t, &reason) == LEDGER_FILLED);
    return t;
}

/* Sells shares of a ticker already held (trade date 20260106, settles
 * 20260107, so no same-day conflict with fill_buy). */
static trade_t fill_sell(sqlite3 *db, const trading_config_t *cfg, const char *acct, const char *ticker,
                         int64_t shares, int64_t price_scaled) {
    test_seed_bar(db, ticker, "TWSE", 20260107, price_scaled, 0, 0);
    char coid[48];
    snprintf(coid, sizeof(coid), "sell-%s", ticker);
    order_t o;
    T_ASSERT(order_submit(db, cfg, acct, coid, ticker, "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, shares,
                          20260106, 20260107, &o) == ORDER_OK);
    trade_t t;
    order_validation_result_t reason = ORDER_OK;
    T_ASSERT(ledger_execute_fill(db, cfg, o.order_id, price_scaled, &t, &reason) == LEDGER_FILLED);
    return t;
}

/* Default commission floors: NT$1 under one board lot, NT$20 from one
 * board lot up, rate 0.1425% rounded half-up to the dollar, then floored.
 * Sells add 0.3% tax with no floor. */
static void test_commission_floors(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT_EQ_I64(cfg.min_commission_scaled, 20LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(cfg.min_commission_odd_lot_scaled, 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(cfg.min_tax_scaled, 0);
    T_ASSERT_EQ_I64(trading_config_min_commission(&cfg, 1), 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(trading_config_min_commission(&cfg, 999), 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(trading_config_min_commission(&cfg, 1000), 20LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(trading_config_min_commission(&cfg, 1500), 20LL * MONEY_SCALE); /* ODD lot type, board floor */

    T_ASSERT(account_create(db, "fee", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    account_t acct;
    int64_t cash = 10000000LL * MONEY_SCALE;

    /* 1 share @ NT$100: 100 * 0.001425 = 0.1425 -> rounds to 0 -> odd-lot floor NT$1. */
    trade_t t = fill_buy(db, &cfg, "fee", "F001", 1, 100LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.gross_amount_scaled, 100LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.tax_scaled, 0);
    T_ASSERT_EQ_I64(t.net_cash_delta_scaled, -101LL * MONEY_SCALE);
    cash -= 101LL * MONEY_SCALE;

    /* 1000 shares @ NT$10: 10,000 * 0.001425 = 14.25 -> 14 -> board-lot floor NT$20. */
    t = fill_buy(db, &cfg, "fee", "F002", 1000, 10LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 20LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.net_cash_delta_scaled, -10020LL * MONEY_SCALE);
    cash -= 10020LL * MONEY_SCALE;

    /* Boundary: 999 shares @ NT$10: 9,990 * 0.001425 = 14.2358 -> 14. The
     * NT$1 odd-lot floor does not bind, and NT$20 is NOT applied. */
    t = fill_buy(db, &cfg, "fee", "F003", 999, 10LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 14LL * MONEY_SCALE);
    cash -= (9990LL + 14LL) * MONEY_SCALE;

    /* Above the floors the rate applies: 999 @ NT$100: 99,900 * 0.001425 =
     * 142.3575 -> 142; 1000 @ NT$100: 142.5 -> 143 (half up). */
    t = fill_buy(db, &cfg, "fee", "F004", 999, 100LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 142LL * MONEY_SCALE);
    cash -= (99900LL + 142LL) * MONEY_SCALE;
    t = fill_buy(db, &cfg, "fee", "F005", 1000, 100LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 143LL * MONEY_SCALE);
    cash -= (100000LL + 143LL) * MONEY_SCALE;

    /* 1500 shares (stored as ODD) @ NT$5: 7,500 * 0.001425 = 10.6875 -> 11
     * -> board-lot floor NT$20, because the floor follows the share count. */
    t = fill_buy(db, &cfg, "fee", "F006", 1500, 5LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 20LL * MONEY_SCALE);
    cash -= (7500LL + 20LL) * MONEY_SCALE;

    T_ASSERT(account_get(db, "fee", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, cash);

    /* Odd-lot sell: 5 of the 999 F004 shares @ NT$40: gross 200;
     * commission 0.285 -> 0 -> floor NT$1; tax 200 * 0.003 = 0.6 -> NT$1;
     * net = 200 - 1 - 1 = 198. */
    t = fill_sell(db, &cfg, "fee", "F004", 5, 40LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.gross_amount_scaled, 200LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.tax_scaled, 1LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.net_cash_delta_scaled, 198LL * MONEY_SCALE);
    cash += 198LL * MONEY_SCALE;

    /* Board-lot sell: all 1000 F002 shares @ NT$10: gross 10,000;
     * commission 14 -> floor NT$20; tax 30 (no floor involved);
     * net = 10,000 - 20 - 30 = 9,950. */
    t = fill_sell(db, &cfg, "fee", "F002", 1000, 10LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 20LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.tax_scaled, 30LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.net_cash_delta_scaled, 9950LL * MONEY_SCALE);
    cash += 9950LL * MONEY_SCALE;

    T_ASSERT(account_get(db, "fee", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, cash);

    /* With both floors set to 0, the 1-share buy pays the rounded rate (0). */
    trading_config_t no_floor = cfg;
    no_floor.min_commission_scaled = 0;
    no_floor.min_commission_odd_lot_scaled = 0;
    t = fill_buy(db, &no_floor, "fee", "F007", 1, 100LL * MONEY_SCALE);
    T_ASSERT_EQ_I64(t.commission_scaled, 0);

    sqlite3_close(db);
}

/* Insufficient cash with an odd lot: the NT$1 floor counts. Cash NT$100
 * buys 1 share at NT$99 (99 + 1 = 100) but not at NT$99.5. */
static void test_odd_lot_insufficient_cash_counts_floor(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);

    T_ASSERT(account_create(db, "poor1", "pw", 100LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "poor2", "pw", 100LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "C001", "TWSE", 20260105, 995000LL, 0, 0); /* NT$99.5 */
    test_seed_bar(db, "C002", "TWSE", 20260105, 99LL * MONEY_SCALE, 0, 0);

    order_t o1, o2;
    T_ASSERT(order_submit(db, &cfg, "poor1", "c1", "C001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1, 20260104,
                          20260105, &o1) == ORDER_OK);
    T_ASSERT(order_submit(db, &cfg, "poor2", "c2", "C002", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1, 20260104,
                          20260105, &o2) == ORDER_OK);

    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 2);
    for (int i = 0; i < n; i++) {
        if (results[i].order_id == o1.order_id) {
            T_ASSERT(results[i].rejected);
            T_ASSERT(results[i].reject_reason == ORDER_ERR_INSUFFICIENT_CASH);
        } else {
            T_ASSERT(results[i].order_id == o2.order_id);
            T_ASSERT(results[i].filled);
        }
    }
    account_t acct;
    T_ASSERT(account_get(db, "poor1", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, 100LL * MONEY_SCALE);
    T_ASSERT(account_get(db, "poor2", &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, 0);

    sqlite3_close(db);
}

static void assert_position(sqlite3 *db, const char *acct_id, const char *ticker, int64_t shares,
                            int64_t avg_cost_scaled, int64_t cash_scaled, int64_t realized_scaled) {
    position_t pos;
    T_ASSERT(portfolio_get(db, acct_id, ticker, "TWSE", &pos) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(pos.shares, shares);
    T_ASSERT_EQ_I64(pos.average_cost_scaled, avg_cost_scaled);
    account_t acct;
    T_ASSERT(account_get(db, acct_id, &acct) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(acct.cash_balance_scaled, cash_scaled);
    T_ASSERT_EQ_I64(acct.realized_pnl_scaled, realized_scaled);
}

static void settle_one(sqlite3 *db, const trading_config_t *cfg, int64_t settlement_date) {
    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, cfg, "TWSE", NULL, settlement_date, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].filled);
}

/* Full odd-lot cycle through the broker: buy 7 @ 123.45, buy 5 @ 50.01,
 * sell 4 @ 140.25, sell the remaining 8 @ 120.10. Starting cash NT$10,000.
 * Every commission here is at or near the NT$1 odd-lot floor. */
static void test_odd_lot_full_cycle(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT(account_create(db, "cyc", "pw", 10000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "CYCL", "TWSE", 20260104, 1234500LL, 0, 0);
    test_seed_bar(db, "CYCL", "TWSE", 20260105, 1234500LL, 0, 0); /* NT$123.45 */
    test_seed_bar(db, "CYCL", "TWSE", 20260106, 500100LL, 0, 0);  /* NT$50.01 */
    test_seed_bar(db, "CYCL", "TWSE", 20260107, 1402500LL, 0, 0); /* NT$140.25 */
    test_seed_bar(db, "CYCL", "TWSE", 20260108, 1201000LL, 0, 0); /* NT$120.10 */
    order_t o;

    /* 1. Buy 7 @ 123.45: gross 864.15; commission 1.2314 -> 1 (= floor);
     * total 865.15; cash 10,000 - 865.15 = 9,134.85;
     * avg = 865.15 / 7 = 123.592857... -> 123.5929. */
    T_ASSERT(order_submit(db, &cfg, "cyc", "cyc-b1", "CYCL", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 7, 20260104,
                          20260105, &o) == ORDER_OK);
    T_ASSERT(o.lot_type == ORDER_LOT_ODD);
    settle_one(db, &cfg, 20260105);
    assert_position(db, "cyc", "CYCL", 7, 1235929LL, 91348500LL, 0);

    /* 2. Buy 5 @ 50.01: gross 250.05; commission 0.3563 -> 0 -> floor 1;
     * total 251.05; cash 9,134.85 - 251.05 = 8,883.80;
     * avg = (7 * 123.5929 + 251.05) / 12 = 1,116.2003 / 12 = 93.01669...
     * -> 93.0167. */
    T_ASSERT(order_submit(db, &cfg, "cyc", "cyc-b2", "CYCL", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 5, 20260105,
                          20260106, &o) == ORDER_OK);
    settle_one(db, &cfg, 20260106);
    assert_position(db, "cyc", "CYCL", 12, 930167LL, 88838000LL, 0);

    /* 3. Sell 4 @ 140.25: gross 561.00; commission 0.7994 -> 1; tax 1.683
     * -> 2; net 558.00; cash 9,441.80; realized = 558 - 4 * 93.0167 =
     * 185.9332. Average cost unchanged. */
    T_ASSERT(order_submit(db, &cfg, "cyc", "cyc-s1", "CYCL", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, 4, 20260106,
                          20260107, &o) == ORDER_OK);
    settle_one(db, &cfg, 20260107);
    assert_position(db, "cyc", "CYCL", 8, 930167LL, 94418000LL, 1859332LL);

    /* Selling more than the 8 held is refused at submission. */
    T_ASSERT(order_submit(db, &cfg, "cyc", "cyc-s-too-many", "CYCL", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, 9,
                          20260107, 20260108, &o) == ORDER_ERR_INSUFFICIENT_SHARES);

    /* 4. Sell the remaining 8 @ 120.10: gross 960.80; commission 1.3691 ->
     * 1; tax 2.8824 -> 3; net 956.80; cash 10,398.60; realized delta =
     * 956.80 - 8 * 93.0167 = 212.6664; total realized 398.5996.
     *
     * Net cash over the cycle is +398.60, but realized P&L is 398.5996:
     * the rounded average cost (93.0167 vs the exact 93.01666...) carries
     * 12 * 0.0000333 = NT$0.0004 into the cost basis. This residual is a
     * property of storing average cost to 1/MONEY_SCALE, not of odd lots,
     * and is pinned here so any change to it is noticed. */
    T_ASSERT(order_submit(db, &cfg, "cyc", "cyc-s2", "CYCL", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, 8, 20260107,
                          20260108, &o) == ORDER_OK);
    settle_one(db, &cfg, 20260108);
    assert_position(db, "cyc", "CYCL", 0, 930167LL, 103986000LL, 3985996LL);

    sqlite3_close(db);
}

/* Same-day buy-and-sell is still banned with odd lots, in both orders. */
static void test_wash_trade_ban_with_odd_lots(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT(account_create(db, "wash", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "W001", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "W001", "TWSE", 20260106, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "W001", "TWSE", 20260107, 100LL * MONEY_SCALE, 0, 0);

    /* Build a 10-share holding first. */
    order_t o;
    T_ASSERT(order_submit(db, &cfg, "wash", "w-seed", "W001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 10,
                          20260104, 20260105, &o) == ORDER_OK);
    settle_one(db, &cfg, 20260105);

    /* Buy 3 then sell 2 on the same day: the sell is refused. */
    T_ASSERT(order_submit(db, &cfg, "wash", "w-buy", "W001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 3, 20260105,
                          20260106, &o) == ORDER_OK);
    T_ASSERT(order_submit(db, &cfg, "wash", "w-sell", "W001", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, 2,
                          20260105, 20260106, &o) == ORDER_ERR_WASH_TRADE_SAME_DAY);

    /* Sell 2 then buy 3 on another day: the buy is refused. */
    T_ASSERT(order_submit(db, &cfg, "wash", "w-sell2", "W001", "TWSE", ORDER_SIDE_SELL, ORDER_LOT_ROUND, 2,
                          20260106, 20260107, &o) == ORDER_OK);
    T_ASSERT(order_submit(db, &cfg, "wash", "w-buy2", "W001", "TWSE", ORDER_SIDE_BUY, ORDER_LOT_ROUND, 3, 20260106,
                          20260107, &o) == ORDER_ERR_WASH_TRADE_SAME_DAY);

    sqlite3_close(db);
}

/* ---- account-scoped settlement ------------------------------------------- */

static order_status_t status_of(sqlite3 *db, const char *acct_id, int64_t order_id) {
    order_t o;
    T_ASSERT(order_get(db, order_id, acct_id, &o) == ORDER_OK);
    return o.status;
}

static int64_t shares_held(sqlite3 *db, const char *acct_id, const char *ticker) {
    position_t pos;
    portfolio_result_t rc = portfolio_get(db, acct_id, ticker, "TWSE", &pos);
    if (rc == PORTFOLIO_NOT_FOUND) return 0;
    T_ASSERT(rc == PORTFOLIO_OK);
    return pos.shares;
}

static int64_t cash_of(sqlite3 *db, const char *acct_id) {
    account_t acct;
    T_ASSERT(account_get(db, acct_id, &acct) == ACCOUNT_OK);
    return acct.cash_balance_scaled;
}

static order_t submit_ok(sqlite3 *db, const trading_config_t *cfg, const char *acct_id, const char *coid,
                         const char *ticker, order_side_t side, int64_t shares, int64_t trade_date,
                         int64_t settlement_date) {
    order_t o;
    T_ASSERT(order_submit(db, cfg, acct_id, coid, ticker, "TWSE", side, ORDER_LOT_ROUND, shares, trade_date,
                          settlement_date, &o) == ORDER_OK);
    return o;
}

/* Settling with an account_id touches only that account's orders; NULL
 * still settles every account, as before; an id that matches no account
 * settles nothing and is not an error. */
static void test_settlement_scoped_to_one_account(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT(account_create(db, "scope_a", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "scope_b", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "S001", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "S002", "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "S001", "TWSE", 20260106, 100LL * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "S002", "TWSE", 20260106, 100LL * MONEY_SCALE, 0, 0);

    order_t a1 = submit_ok(db, &cfg, "scope_a", "a1", "S001", ORDER_SIDE_BUY, 1000, 20260104, 20260105);
    order_t b1 = submit_ok(db, &cfg, "scope_b", "b1", "S002", ORDER_SIDE_BUY, 1000, 20260104, 20260105);

    settlement_result_t results[8];
    int n = -1;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "nobody", 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 0);
    T_ASSERT(status_of(db, "scope_a", a1.order_id) == ORDER_STATUS_PENDING);
    T_ASSERT(status_of(db, "scope_b", b1.order_id) == ORDER_STATUS_PENDING);

    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "scope_a", 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT_EQ_I64(results[0].order_id, a1.order_id);
    T_ASSERT(results[0].filled);
    T_ASSERT(status_of(db, "scope_a", a1.order_id) == ORDER_STATUS_FILLED);
    T_ASSERT(status_of(db, "scope_b", b1.order_id) == ORDER_STATUS_PENDING);
    T_ASSERT_EQ_I64(cash_of(db, "scope_b"), 10000000LL * MONEY_SCALE);

    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "scope_b", 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT_EQ_I64(results[0].order_id, b1.order_id);
    T_ASSERT(results[0].filled);
    T_ASSERT(status_of(db, "scope_b", b1.order_id) == ORDER_STATUS_FILLED);

    /* Settling A again finds nothing left for it. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "scope_a", 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 0);

    /* Next day: NULL settles both accounts in one run, as before. */
    order_t a2 = submit_ok(db, &cfg, "scope_a", "a2", "S002", ORDER_SIDE_BUY, 1000, 20260105, 20260106);
    order_t b2 = submit_ok(db, &cfg, "scope_b", "b2", "S001", ORDER_SIDE_BUY, 1000, 20260105, 20260106);
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260106, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 2);
    T_ASSERT(results[0].filled && results[1].filled);
    T_ASSERT(status_of(db, "scope_a", a2.order_id) == ORDER_STATUS_FILLED);
    T_ASSERT(status_of(db, "scope_b", b2.order_id) == ORDER_STATUS_FILLED);

    sqlite3_close(db);
}

/* The parallel-runner race, replayed deterministically on one DB.
 *
 * Runner B is on day T = 20260105 and submits a SELL of X and a BUY of Y,
 * both settling on 20260106. B can only afford Y with the SELL's
 * proceeds. Runner A, already on day 20260106, settles 20260106 between
 * B's two submissions. Then B reaches 20260106 and settles it itself.
 *
 * Numbers (default fees): B starts with NT$200,000 and first buys 1000 X
 * @ 100 on 20260105 (100,000 + commission 143), leaving 99,857. Selling
 * 1000 X @ 100 on 20260106 nets 100,000 - 143 - 300 tax = 99,557, so cash
 * becomes 199,414. Buying 1000 Y @ 150 costs 150,000 + 214 = 150,214:
 * more than 99,857, less than 199,414. Sequential end state: cash
 * NT$49,200, no X, 1000 Y. */
typedef enum { RACE_SEQUENTIAL, RACE_MIDDLE_SETTLE_A_ONLY, RACE_MIDDLE_SETTLE_ALL } race_mode_t;

typedef struct {
    int64_t cash_scaled;
    int64_t x_shares;
    int64_t y_shares;
    order_status_t sell_status;
    order_status_t buy_status;
} race_outcome_t;

static race_outcome_t run_race(race_mode_t mode, bool buy_first) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT(account_create(db, "race_a", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "race_b", "pw", 200000LL * MONEY_SCALE) == ACCOUNT_OK);
    const char *tickers[] = {"RX01", "RY01", "RZ01"};
    const int64_t prices[] = {100, 150, 100};
    for (int i = 0; i < 3; i++) {
        test_seed_bar(db, tickers[i], "TWSE", 20260105, prices[i] * MONEY_SCALE, 0, 0);
        test_seed_bar(db, tickers[i], "TWSE", 20260106, prices[i] * MONEY_SCALE, 0, 0);
    }

    /* Day 20260105: B's earlier buy of X settles (B's own runner). */
    submit_ok(db, &cfg, "race_b", "b-seed", "RX01", ORDER_SIDE_BUY, 1000, 20260104, 20260105);
    settlement_result_t results[8];
    int n = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "race_b", 20260105, results, 8, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].filled);
    T_ASSERT_EQ_I64(cash_of(db, "race_b"), 99857LL * MONEY_SCALE);

    /* A placed its own order for 20260106 the day before. */
    order_t a_buy = submit_ok(db, &cfg, "race_a", "a-buy", "RZ01", ORDER_SIDE_BUY, 1000, 20260105, 20260106);

    /* B submits its two orders for 20260106, one HTTP request at a time;
     * in the race modes, A's settle(20260106) lands in between. */
    order_t b_sell, b_buy;
    memset(&b_sell, 0, sizeof(b_sell));
    memset(&b_buy, 0, sizeof(b_buy));
    for (int step = 0; step < 2; step++) {
        bool buy_now = (step == 0) == buy_first;
        if (buy_now) {
            b_buy = submit_ok(db, &cfg, "race_b", "b-buy", "RY01", ORDER_SIDE_BUY, 1000, 20260105, 20260106);
        } else {
            b_sell = submit_ok(db, &cfg, "race_b", "b-sell", "RX01", ORDER_SIDE_SELL, 1000, 20260105, 20260106);
        }
        if (step == 0 && mode == RACE_MIDDLE_SETTLE_A_ONLY) {
            T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "race_a", 20260106, results, 8, &n) == BROKER_OK);
            T_ASSERT_EQ_I64(n, 1);
            T_ASSERT_EQ_I64(results[0].order_id, a_buy.order_id);
            T_ASSERT(results[0].filled);
            /* B's first order was not touched by A's run. */
            const order_t *first = buy_first ? &b_buy : &b_sell;
            T_ASSERT(status_of(db, "race_b", first->order_id) == ORDER_STATUS_PENDING);
            T_ASSERT_EQ_I64(cash_of(db, "race_b"), 99857LL * MONEY_SCALE);
        } else if (step == 0 && mode == RACE_MIDDLE_SETTLE_ALL) {
            /* The old behaviour: A's settle covers every account. */
            T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260106, results, 8, &n) == BROKER_OK);
            T_ASSERT_EQ_I64(n, 2); /* A's order and B's first order */
        }
    }

    /* B reaches 20260106 and settles. In the sequential run nobody settled
     * in between, and A's order settles in A's own call afterwards. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "race_b", 20260106, results, 8, &n) == BROKER_OK);
    if (mode == RACE_SEQUENTIAL) {
        T_ASSERT_EQ_I64(n, 2);
        T_ASSERT(results[0].side == ORDER_SIDE_SELL); /* SELL first within the scoped run */
        T_ASSERT(results[1].side == ORDER_SIDE_BUY);
        T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "race_a", 20260106, results, 8, &n) == BROKER_OK);
        T_ASSERT_EQ_I64(n, 1);
    } else if (mode == RACE_MIDDLE_SETTLE_A_ONLY) {
        T_ASSERT_EQ_I64(n, 2); /* both of B's orders, SELL before BUY */
        T_ASSERT(results[0].side == ORDER_SIDE_SELL);
        T_ASSERT(results[1].side == ORDER_SIDE_BUY);
    }
    T_ASSERT(status_of(db, "race_a", a_buy.order_id) == ORDER_STATUS_FILLED);

    race_outcome_t out;
    out.cash_scaled = cash_of(db, "race_b");
    out.x_shares = shares_held(db, "race_b", "RX01");
    out.y_shares = shares_held(db, "race_b", "RY01");
    out.sell_status = status_of(db, "race_b", b_sell.order_id);
    out.buy_status = status_of(db, "race_b", b_buy.order_id);
    sqlite3_close(db);
    return out;
}

static void assert_same_outcome(const race_outcome_t *got, const race_outcome_t *want) {
    T_ASSERT_EQ_I64(got->cash_scaled, want->cash_scaled);
    T_ASSERT_EQ_I64(got->x_shares, want->x_shares);
    T_ASSERT_EQ_I64(got->y_shares, want->y_shares);
    T_ASSERT(got->sell_status == want->sell_status);
    T_ASSERT(got->buy_status == want->buy_status);
}

static void test_parallel_runner_race_is_closed_by_account_scope(void) {
    for (int buy_first = 0; buy_first <= 1; buy_first++) {
        race_outcome_t seq = run_race(RACE_SEQUENTIAL, buy_first);
        T_ASSERT(seq.sell_status == ORDER_STATUS_FILLED);
        T_ASSERT(seq.buy_status == ORDER_STATUS_FILLED);
        T_ASSERT_EQ_I64(seq.cash_scaled, 49200LL * MONEY_SCALE);
        T_ASSERT_EQ_I64(seq.x_shares, 0);
        T_ASSERT_EQ_I64(seq.y_shares, 1000);

        /* The fix: A's account-scoped settle in the middle changes nothing
         * for B, whichever order B submits in. */
        race_outcome_t scoped = run_race(RACE_MIDDLE_SETTLE_A_ONLY, buy_first);
        assert_same_outcome(&scoped, &seq);
    }

    /* The bug being fixed: with a settle for ALL accounts in the middle,
     * B's BUY submitted first is settled alone, before the SELL exists,
     * and is rejected for insufficient cash. B ends up with the sale
     * proceeds and no Y. */
    race_outcome_t seq = run_race(RACE_SEQUENTIAL, true);
    race_outcome_t raced = run_race(RACE_MIDDLE_SETTLE_ALL, true);
    T_ASSERT(raced.buy_status == ORDER_STATUS_REJECTED);
    T_ASSERT(raced.sell_status == ORDER_STATUS_FILLED);
    T_ASSERT_EQ_I64(raced.y_shares, 0);
    T_ASSERT_EQ_I64(raced.cash_scaled, 199414LL * MONEY_SCALE);
    T_ASSERT(raced.cash_scaled != seq.cash_scaled);

    /* With the SELL submitted first, the early global settle fills the
     * SELL before the BUY exists, so the BUY still finds the proceeds:
     * that order of submission happens to come out the same. It is the
     * BUY-first order above that the old behaviour gets wrong. */
    race_outcome_t sell_first_raced = run_race(RACE_MIDDLE_SETTLE_ALL, false);
    race_outcome_t sell_first_seq = run_race(RACE_SEQUENTIAL, false);
    assert_same_outcome(&sell_first_raced, &sell_first_seq);
}

/* Capacity: a run whose matching orders do not all fit settles nothing,
 * leaves every order PENDING and reports the number that matched. */
static int64_t count_pending(sqlite3 *db, const char *acct_id) {
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM orders WHERE account_id = ? AND status = 'PENDING';", -1,
                                &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_text(stmt, 1, acct_id, -1, SQLITE_TRANSIENT);
    T_ASSERT(sqlite3_step(stmt) == SQLITE_ROW);
    int64_t n = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return n;
}

static void test_settlement_that_does_not_fit_settles_nothing(void) {
    trading_config_t cfg;
    sqlite3 *db = setup_db_with_config(&cfg);
    T_ASSERT(account_create(db, "lim", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "lim_other", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    const char *tickers[] = {"L001", "L002", "L003"};
    for (int i = 0; i < 3; i++) {
        test_seed_bar(db, tickers[i], "TWSE", 20260105, 100LL * MONEY_SCALE, 0, 0);
        char coid[16];
        snprintf(coid, sizeof(coid), "lim-%d", i);
        submit_ok(db, &cfg, "lim", coid, tickers[i], ORDER_SIDE_BUY, 1000, 20260104, 20260105);
    }
    submit_ok(db, &cfg, "lim_other", "other-1", "L001", ORDER_SIDE_BUY, 1000, 20260104, 20260105);

    settlement_result_t results[8];
    int n = 0;
    /* All accounts: 4 orders, room for 3. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260105, results, 3, &n) == BROKER_ERR_TOO_MANY_ORDERS);
    T_ASSERT_EQ_I64(n, 4);
    T_ASSERT_EQ_I64(count_pending(db, "lim"), 3);
    T_ASSERT_EQ_I64(count_pending(db, "lim_other"), 1);
    T_ASSERT_EQ_I64(cash_of(db, "lim"), 10000000LL * MONEY_SCALE);

    /* One account: 3 orders, room for 2. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "lim", 20260105, results, 2, &n) == BROKER_ERR_TOO_MANY_ORDERS);
    T_ASSERT_EQ_I64(n, 3);
    T_ASSERT_EQ_I64(count_pending(db, "lim"), 3);

    /* The limit applies to the selected orders only. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "lim_other", 20260105, results, 2, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 1);
    T_ASSERT(results[0].filled);

    /* Exactly enough room settles everything. */
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "lim", 20260105, results, 3, &n) == BROKER_OK);
    T_ASSERT_EQ_I64(n, 3);
    T_ASSERT_EQ_I64(count_pending(db, "lim"), 0);

    /* The per-side list limit holds even when max_results is large: one
     * more SELL than BROKER_MAX_ORDERS_PER_SIDE is refused as a whole.
     * The rows are inserted directly; nothing reads their holdings since
     * nothing is processed. */
    T_ASSERT(account_create(db, "cap", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    char sql[640];
    snprintf(sql, sizeof(sql),
             "WITH RECURSIVE k(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM k WHERE i < %d) "
             "INSERT INTO orders (client_order_id, account_id, ticker, market, side, lot_type, shares, "
             "trade_date, settlement_date, status, created_at) "
             "SELECT printf('cap-%%d', i), 'cap', printf('K%%04d', i), 'TWSE', 'SELL', 'ROUND', 1000, "
             "20260106, 20260107, 'PENDING', 0 FROM k;",
             BROKER_MAX_ORDERS_PER_SIDE);
    T_ASSERT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    T_ASSERT_EQ_I64(count_pending(db, "cap"), BROKER_MAX_ORDERS_PER_SIDE + 1);

    int big = 2 * BROKER_MAX_ORDERS_PER_SIDE + 2;
    settlement_result_t *big_results = calloc((size_t)big, sizeof(*big_results));
    T_ASSERT(big_results != NULL);
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", "cap", 20260107, big_results, big, &n) ==
             BROKER_ERR_TOO_MANY_ORDERS);
    T_ASSERT_EQ_I64(n, BROKER_MAX_ORDERS_PER_SIDE + 1);
    T_ASSERT_EQ_I64(count_pending(db, "cap"), BROKER_MAX_ORDERS_PER_SIDE + 1);
    free(big_results);

    sqlite3_close(db);
}

/* ---- trading_config_from_env --------------------------------------------- */

static const char *const ENV_VARS[] = {"ALLOW_ODD_LOT", "MIN_COMMISSION_TWD", "MIN_COMMISSION_ODD_LOT_TWD"};
#define ENV_VAR_COUNT (sizeof(ENV_VARS) / sizeof(ENV_VARS[0]))

typedef struct {
    bool was_set[ENV_VAR_COUNT];
    char *value[ENV_VAR_COUNT];
} env_backup_t;

static void env_save(env_backup_t *b) {
    for (size_t i = 0; i < ENV_VAR_COUNT; i++) {
        const char *v = getenv(ENV_VARS[i]);
        b->was_set[i] = (v != NULL);
        b->value[i] = v ? strdup(v) : NULL;
    }
}

static void env_clear(void) {
    for (size_t i = 0; i < ENV_VAR_COUNT; i++) T_ASSERT(unsetenv(ENV_VARS[i]) == 0);
}

static void env_restore(env_backup_t *b) {
    for (size_t i = 0; i < ENV_VAR_COUNT; i++) {
        if (b->was_set[i]) {
            T_ASSERT(setenv(ENV_VARS[i], b->value[i], 1) == 0);
        } else {
            T_ASSERT(unsetenv(ENV_VARS[i]) == 0);
        }
        free(b->value[i]);
        b->value[i] = NULL;
    }
}

/* Runs trading_config_from_env with exactly one variable set (or none if
 * name is NULL); the environment is cleared before and restored after. */
static trading_config_t config_with_env(const char *name, const char *value) {
    env_backup_t backup;
    env_save(&backup);
    env_clear();
    if (name) T_ASSERT(setenv(name, value, 1) == 0);
    trading_config_t cfg;
    trading_config_from_env(&cfg);
    env_restore(&backup);
    return cfg;
}

static void assert_floors_and_switch(const trading_config_t *cfg, bool allow_odd_lot, int64_t board_twd,
                                     int64_t odd_twd) {
    T_ASSERT(cfg->allow_odd_lot == allow_odd_lot);
    T_ASSERT_EQ_I64(cfg->min_commission_scaled, board_twd * MONEY_SCALE);
    T_ASSERT_EQ_I64(cfg->min_commission_odd_lot_scaled, odd_twd * MONEY_SCALE);
}

static void test_trading_config_from_env(void) {
    trading_config_t def;
    trading_config_default(&def);

    /* Unset -> identical to the defaults. */
    trading_config_t cfg = config_with_env(NULL, NULL);
    T_ASSERT(cfg.allow_odd_lot == def.allow_odd_lot);
    T_ASSERT_EQ_I64(cfg.min_commission_scaled, def.min_commission_scaled);
    T_ASSERT_EQ_I64(cfg.min_commission_odd_lot_scaled, def.min_commission_odd_lot_scaled);
    T_ASSERT_EQ_I64(cfg.commission_rate_scaled, def.commission_rate_scaled);
    T_ASSERT_EQ_I64(cfg.sell_transaction_tax_rate_scaled, def.sell_transaction_tax_rate_scaled);
    T_ASSERT_EQ_I64(cfg.min_tax_scaled, def.min_tax_scaled);
    T_ASSERT_EQ_I64(cfg.board_lot_size, def.board_lot_size);
    assert_floors_and_switch(&cfg, true, 20, 1);

    /* Empty -> default. */
    cfg = config_with_env("ALLOW_ODD_LOT", "");
    assert_floors_and_switch(&cfg, true, 20, 1);
    cfg = config_with_env("MIN_COMMISSION_TWD", "");
    assert_floors_and_switch(&cfg, true, 20, 1);
    cfg = config_with_env("MIN_COMMISSION_ODD_LOT_TWD", "");
    assert_floors_and_switch(&cfg, true, 20, 1);

    /* Each variable applied. */
    cfg = config_with_env("ALLOW_ODD_LOT", "false");
    assert_floors_and_switch(&cfg, false, 20, 1);
    cfg = config_with_env("ALLOW_ODD_LOT", "0");
    assert_floors_and_switch(&cfg, false, 20, 1);
    cfg = config_with_env("ALLOW_ODD_LOT", "FALSE");
    assert_floors_and_switch(&cfg, false, 20, 1);
    cfg = config_with_env("ALLOW_ODD_LOT", "true");
    assert_floors_and_switch(&cfg, true, 20, 1);
    cfg = config_with_env("ALLOW_ODD_LOT", "1");
    assert_floors_and_switch(&cfg, true, 20, 1);
    cfg = config_with_env("MIN_COMMISSION_TWD", "25");
    assert_floors_and_switch(&cfg, true, 25, 1);
    cfg = config_with_env("MIN_COMMISSION_TWD", "0");
    assert_floors_and_switch(&cfg, true, 0, 1);
    cfg = config_with_env("MIN_COMMISSION_ODD_LOT_TWD", "5");
    assert_floors_and_switch(&cfg, true, 20, 5);
    cfg = config_with_env("MIN_COMMISSION_ODD_LOT_TWD", "0");
    assert_floors_and_switch(&cfg, true, 20, 0);

    /* Malformed or negative -> default (a warning goes to stderr). */
    const char *bad_bools[] = {"yes", "2", "tru", " true", "false "};
    for (size_t i = 0; i < sizeof(bad_bools) / sizeof(bad_bools[0]); i++) {
        cfg = config_with_env("ALLOW_ODD_LOT", bad_bools[i]);
        assert_floors_and_switch(&cfg, true, 20, 1);
    }
    const char *bad_amounts[] = {"-1", "-20", "abc", "20.5", "1e3", "20x", " 20", "+5",
                                 "99999999999999999999", "922337203685478"};
    for (size_t i = 0; i < sizeof(bad_amounts) / sizeof(bad_amounts[0]); i++) {
        cfg = config_with_env("MIN_COMMISSION_TWD", bad_amounts[i]);
        assert_floors_and_switch(&cfg, true, 20, 1);
        cfg = config_with_env("MIN_COMMISSION_ODD_LOT_TWD", bad_amounts[i]);
        assert_floors_and_switch(&cfg, true, 20, 1);
    }

    /* All three together; the other fields stay at their defaults. */
    {
        env_backup_t backup;
        env_save(&backup);
        env_clear();
        T_ASSERT(setenv("ALLOW_ODD_LOT", "false", 1) == 0);
        T_ASSERT(setenv("MIN_COMMISSION_TWD", "30", 1) == 0);
        T_ASSERT(setenv("MIN_COMMISSION_ODD_LOT_TWD", "2", 1) == 0);
        trading_config_from_env(&cfg);
        env_restore(&backup);
        assert_floors_and_switch(&cfg, false, 30, 2);
        T_ASSERT_EQ_I64(cfg.commission_rate_scaled, def.commission_rate_scaled);
        T_ASSERT_EQ_I64(cfg.sell_transaction_tax_rate_scaled, def.sell_transaction_tax_rate_scaled);
        T_ASSERT_EQ_I64(cfg.board_lot_size, def.board_lot_size);
    }
}

int main(void) {
    test_buy_exceeding_cash_is_rejected();
    test_sell_exceeding_holdings_is_rejected();
    test_duplicate_fill_is_prevented();
    test_multiple_orders_never_produce_negative_cash();
    test_realized_and_unrealized_pnl_are_correct();
    test_suspended_ticker_blocks_trade_but_keeps_position();
    test_duplicate_order_and_wash_trade_ban();
    test_share_validation_and_lot_type();
    test_odd_lot_orders_accepted_with_derived_lot_type();
    test_odd_lot_switch_off_restores_board_lot_rule();
    test_commission_floors();
    test_odd_lot_insufficient_cash_counts_floor();
    test_odd_lot_full_cycle();
    test_wash_trade_ban_with_odd_lots();
    test_settlement_scoped_to_one_account();
    test_parallel_runner_race_is_closed_by_account_scope();
    test_settlement_that_does_not_fit_settles_nothing();
    test_trading_config_from_env();
    printf("test_trading_rules: all passed\n");
    return 0;
}
