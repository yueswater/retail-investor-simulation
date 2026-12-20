#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * test_checkpoint_resume.c
 *
 * Covers two distinct Phase 5 resume/idempotency guarantees from the
 * spec's test section, both directly against bankcore (no HTTP/sockets
 * needed -- see backtest_runner.h's top comment on why
 * backtest_run_one_day() is transport-agnostic):
 *
 *   1. Order-level idempotency: resubmitting the SAME deterministic
 *      client_order_id (as backtest_make_client_order_id() would produce
 *      if backtest_runner retried the same day after a crash, before
 *      reaching the checkpoint-write step) never creates a second order
 *      row, and re-running settlement for an already-decided order never
 *      double-charges cash or double-books a trade.
 *
 *   2. Day-level checkpoint/resume: running backtest_run_one_day() across
 *      an ascending sequence of trading days, then re-running the exact
 *      same sequence again (simulating a process restart), must (a) only
 *      perform settlement/decision work once per day -- the second pass
 *      is a total no-op -- and (b) leave the checkpoint table holding
 *      exactly the days processed, strictly in ascending order (proving
 *      "agent decisions execute in date order, never skipped or
 *      reordered").
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "account.h"
#include "backtest_runner.h"
#include "broker.h"
#include "config.h"
#include "ledger.h"
#include "money.h"
#include "order.h"
#include "test_helpers.h"

/* ---- test 1: order-level idempotency --------------------------------------- */

static void test_order_resubmission_is_idempotent(void) {
    sqlite3 *db = test_open_db();
    trading_config_t cfg;
    trading_config_default(&cfg);

    T_ASSERT(account_create(db, "agent_resume", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "1101", "TWSE", 20260101, 5000 * MONEY_SCALE, 0, 0);
    test_seed_bar(db, "1101", "TWSE", 20260102, 5000 * MONEY_SCALE, 0, 0);

    char client_order_id[192];
    backtest_make_client_order_id(client_order_id, sizeof(client_order_id), "exp1", "agent_resume",
                                   20260101, "1101", ORDER_SIDE_BUY);

    order_t order1;
    order_validation_result_t rc1 = order_submit(db, &cfg, "agent_resume", client_order_id, "1101", "TWSE",
                                                   ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000, 20260101, 20260102,
                                                   &order1);
    T_ASSERT(rc1 == ORDER_OK);

    /* Resubmission with the SAME deterministic client_order_id (the retry
     * path after a hypothetical crash before the checkpoint was written)
     * must return the EXISTING order, not create a second row. */
    order_t order2;
    order_validation_result_t rc2 = order_submit(db, &cfg, "agent_resume", client_order_id, "1101", "TWSE",
                                                   ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000, 20260101, 20260102,
                                                   &order2);
    T_ASSERT(rc2 == ORDER_OK);
    T_ASSERT_EQ_I64(order1.order_id, order2.order_id);

    sqlite3_stmt *count_stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM orders WHERE account_id='agent_resume';", -1,
                                  &count_stmt, NULL) == SQLITE_OK);
    T_ASSERT(sqlite3_step(count_stmt) == SQLITE_ROW);
    T_ASSERT_EQ_I64(sqlite3_column_int64(count_stmt, 0), 1); /* exactly one order row, not two */
    sqlite3_finalize(count_stmt);

    account_summary_t before;
    T_ASSERT(account_get_summary(db, "agent_resume", 0, &before) == ACCOUNT_OK);

    settlement_result_t results[16];
    int num_results = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260102, results, 16, &num_results) == BROKER_OK);
    T_ASSERT_EQ_I64(num_results, 1);
    T_ASSERT(results[0].filled);

    account_summary_t after_first_settle;
    T_ASSERT(account_get_summary(db, "agent_resume", 0, &after_first_settle) == ACCOUNT_OK);
    T_ASSERT(after_first_settle.cash_balance_scaled < before.cash_balance_scaled); /* cash was deducted once */

    /* Re-running settlement for the same date (simulating backtest_runner
     * re-triggering T+1 settlement after a restart) must find nothing left
     * PENDING -- the order is already FILLED -- so it is a pure no-op:
     * zero results, and cash is NOT deducted a second time. */
    int num_results2 = 0;
    T_ASSERT(broker_run_settlement(db, &cfg, "TWSE", NULL, 20260102, results, 16, &num_results2) == BROKER_OK);
    T_ASSERT_EQ_I64(num_results2, 0);

    account_summary_t after_second_settle;
    T_ASSERT(account_get_summary(db, "agent_resume", 0, &after_second_settle) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(after_second_settle.cash_balance_scaled, after_first_settle.cash_balance_scaled);

    trade_t trades[16];
    int num_trades = 0;
    T_ASSERT(ledger_list_trades_by_account(db, "agent_resume", trades, 16, &num_trades));
    T_ASSERT_EQ_I64(num_trades, 1); /* exactly one trade, never double-booked */

    sqlite3_close(db);
}

/* ---- test 1b: idempotency key must include shares -------------------------- */

static void test_order_resubmission_with_different_shares_is_rejected(void) {
    sqlite3 *db = test_open_db();
    trading_config_t cfg;
    trading_config_default(&cfg);

    T_ASSERT(account_create(db, "agent_resume2", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    test_seed_bar(db, "1101", "TWSE", 20260101, 5000 * MONEY_SCALE, 0, 0);

    char client_order_id[192];
    backtest_make_client_order_id(client_order_id, sizeof(client_order_id), "exp1", "agent_resume2",
                                   20260101, "1101", ORDER_SIDE_BUY);

    order_t order1;
    T_ASSERT(order_submit(db, &cfg, "agent_resume2", client_order_id, "1101", "TWSE", ORDER_SIDE_BUY,
                            ORDER_LOT_ROUND, 1000, 20260101, 20260102, &order1) == ORDER_OK);

    /* A retry under the SAME deterministic client_order_id but with a
     * DIFFERENT share count (e.g. the model gave a different answer across
     * a crash/restart) must be rejected, not silently return the original
     * 1000-share order as if the new share count had been accepted. */
    order_t order2;
    order_validation_result_t rc2 = order_submit(db, &cfg, "agent_resume2", client_order_id, "1101", "TWSE",
                                                   ORDER_SIDE_BUY, ORDER_LOT_ROUND, 2000, 20260101, 20260102,
                                                   &order2);
    T_ASSERT(rc2 == ORDER_ERR_DUPLICATE_ORDER);

    sqlite3_stmt *count_stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM orders WHERE account_id='agent_resume2';", -1,
                                  &count_stmt, NULL) == SQLITE_OK);
    T_ASSERT(sqlite3_step(count_stmt) == SQLITE_ROW);
    T_ASSERT_EQ_I64(sqlite3_column_int64(count_stmt, 0), 1); /* still exactly one order row */
    sqlite3_finalize(count_stmt);

    order_t reloaded;
    T_ASSERT(order_get(db, order1.order_id, "agent_resume2", &reloaded) == ORDER_OK);
    T_ASSERT_EQ_I64(reloaded.shares, 1000); /* the original order was never mutated to 2000 */

    sqlite3_close(db);
}

/* ---- test 2: day-level checkpoint/resume + ordering ------------------------ */

typedef struct {
    sqlite3 *bank_db;
    const trading_config_t *cfg;
    int call_count;
} settle_ctx_t;

static int direct_settle_fn(void *ctx_, const char *market, int64_t settlement_date) {
    settle_ctx_t *ctx = (settle_ctx_t *)ctx_;
    ctx->call_count++;
    settlement_result_t results[16];
    int num_results = 0;
    broker_result_t rc =
        broker_run_settlement(ctx->bank_db, ctx->cfg, market, NULL, settlement_date, results, 16, &num_results);
    return (rc == BROKER_OK) ? 0 : -1;
}

typedef struct {
    sqlite3 *bank_db;
    const trading_config_t *cfg;
    const char *account_id;
    int call_count;
} submit_ctx_t;

static int direct_submit_fn(void *ctx_, const char *client_order_id, const char *ticker, const char *market,
                             order_side_t side, int64_t shares, int64_t trade_date, int64_t settlement_date) {
    submit_ctx_t *ctx = (submit_ctx_t *)ctx_;
    ctx->call_count++;
    order_t order;
    order_validation_result_t rc =
        order_submit(ctx->bank_db, ctx->cfg, ctx->account_id, client_order_id, ticker, market, side,
                     ORDER_LOT_ROUND, shares, trade_date, settlement_date, &order);
    return (rc == ORDER_OK) ? 0 : -1;
}

static int locate_prompts_dir(void) {
    static const char *const candidates[] = {"prompts", "../prompts", "../../prompts", "../../../prompts"};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        char probe[512];
        snprintf(probe, sizeof(probe), "%s/decision.schema.json", candidates[i]);
        if (access(probe, R_OK) == 0) {
            setenv("PROMPTS_DIR", candidates[i], 1);
            return 1;
        }
    }
    return 0;
}

static void test_checkpoint_skips_on_resume_and_preserves_order(void) {
    setenv("DRY_RUN", "true", 1);
    T_ASSERT(locate_prompts_dir());

    sqlite3 *bank_db = test_open_db();
    T_ASSERT(account_create(bank_db, "agent_x", "pw", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);

    sqlite3 *state_db = NULL;
    T_ASSERT(sqlite3_open(":memory:", &state_db) == SQLITE_OK);

    trading_config_t cfg;
    trading_config_default(&cfg);

    settle_ctx_t settle_ctx = {bank_db, &cfg, 0};
    submit_ctx_t submit_ctx = {bank_db, &cfg, "agent_x", 0};

    agent_runner_config_t agent_cfg = agent_runner_config_from_env("agent_x", "neutral");
    budget_state_t budget_state;
    budget_state_init(&budget_state);

    const int64_t dates[5] = {20260101, 20260102, 20260103, 20260104, 20260105};
    const char *experiment_id = "checkpoint-order-test";

    /* --- first pass: process all 5 days in ascending order --- */
    for (int i = 0; i < 5; i++) {
        market_snapshot_t snapshot;
        char date_text[32];
        snprintf(date_text, sizeof(date_text), "2026-01-%02d", (int)(dates[i] % 100));
        market_snapshot_init(&snapshot, date_text, "trivial snapshot for checkpoint/resume test");

        backtest_day_result_t rc =
            backtest_run_one_day(state_db, experiment_id, "agent_x", "TWSE", dates[i], dates[i] + 1,
                                  &agent_cfg, &budget_state, &snapshot, direct_settle_fn, &settle_ctx,
                                  direct_submit_fn, &submit_ctx);
        T_ASSERT(rc == BACKTEST_DAY_OK);
        market_snapshot_free(&snapshot);
    }
    T_ASSERT_EQ_I64(settle_ctx.call_count, 5);

    /* Checkpoint rows must be exactly the 5 dates, in ascending order --
     * proving dates were processed in sequence, none skipped, none
     * duplicated. */
    sqlite3_stmt *stmt = NULL;
    T_ASSERT(sqlite3_prepare_v2(state_db,
                                  "SELECT trade_date FROM backtest_checkpoint WHERE experiment_id=? AND "
                                  "agent_id='agent_x' ORDER BY trade_date ASC;",
                                  -1, &stmt, NULL) == SQLITE_OK);
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    int i = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        T_ASSERT(i < 5);
        T_ASSERT_EQ_I64(sqlite3_column_int64(stmt, 0), dates[i]);
        i++;
    }
    T_ASSERT_EQ_I64(i, 5);
    sqlite3_finalize(stmt);

    /* --- second pass: simulate a restart by re-running the identical
     * sequence. Every day must now be SKIPPED, and absolutely no
     * additional settlement work (or re-decision) must occur. --- */
    for (int j = 0; j < 5; j++) {
        market_snapshot_t snapshot;
        char date_text[32];
        snprintf(date_text, sizeof(date_text), "2026-01-%02d", (int)(dates[j] % 100));
        market_snapshot_init(&snapshot, date_text, "trivial snapshot for checkpoint/resume test");

        backtest_day_result_t rc =
            backtest_run_one_day(state_db, experiment_id, "agent_x", "TWSE", dates[j], dates[j] + 1,
                                  &agent_cfg, &budget_state, &snapshot, direct_settle_fn, &settle_ctx,
                                  direct_submit_fn, &submit_ctx);
        T_ASSERT(rc == BACKTEST_DAY_SKIPPED_CHECKPOINT);
        market_snapshot_free(&snapshot);
    }
    T_ASSERT_EQ_I64(settle_ctx.call_count, 5); /* unchanged -- no re-settlement on resume */

    agent_runner_config_free(&agent_cfg);
    sqlite3_close(state_db);
    sqlite3_close(bank_db);
}

/* ---- test 3: decision cache survives a "crash before checkpoint" --------- */

static int always_ok_settle_fn(void *ctx_, const char *market, int64_t settlement_date) {
    (void)ctx_;
    (void)market;
    (void)settlement_date;
    return 0;
}

typedef struct {
    char last_ticker[32];
    int call_count;
} spy_submit_ctx_t;

static int spy_submit_fn(void *ctx_, const char *client_order_id, const char *ticker, const char *market,
                          order_side_t side, int64_t shares, int64_t trade_date, int64_t settlement_date) {
    (void)client_order_id;
    (void)market;
    (void)side;
    (void)shares;
    (void)trade_date;
    (void)settlement_date;
    spy_submit_ctx_t *ctx = (spy_submit_ctx_t *)ctx_;
    strncpy(ctx->last_ticker, ticker, sizeof(ctx->last_ticker) - 1);
    ctx->call_count++;
    return 0;
}

static void test_decision_cache_is_used_instead_of_recalling_model(void) {
    setenv("DRY_RUN", "true", 1);
    T_ASSERT(locate_prompts_dir());

    sqlite3 *state_db = NULL;
    T_ASSERT(sqlite3_open(":memory:", &state_db) == SQLITE_OK);

    const char *experiment_id = "decision-cache-test";
    const char *agent_id = "agent_cache";
    const int64_t trade_date = 20260201;

    /* Simulate "a prior run already got a decision from the model and
     * persisted it, then crashed before writing the day's checkpoint" --
     * by calling the cache-store function directly, exactly as
     * backtest_run_one_day itself would have, with a decision whose
     * ticker ("FAKE_CACHED") could never come from the real DRY_RUN path
     * (which always produces zero orders). If the day-runner actually
     * re-calls the model instead of consulting the cache, the submitted
     * order list will be empty, not this fake one. */
    pending_order_t fake_order;
    memset(&fake_order, 0, sizeof(fake_order));
    strncpy(fake_order.market, "TWSE", sizeof(fake_order.market) - 1);
    strncpy(fake_order.ticker, "FAKE_CACHED", sizeof(fake_order.ticker) - 1);
    fake_order.action = DECISION_ACTION_BUY;
    fake_order.shares = 1000;
    {
        const char *reason_text = "injected by test, proves the cache path was used";
        fake_order.reason = (char *)malloc(strlen(reason_text) + 1);
        memcpy(fake_order.reason, reason_text, strlen(reason_text) + 1);
    }
    pending_order_list_t fake_list = {&fake_order, 1};

    T_ASSERT(backtest_decision_cache_ensure_schema(state_db) == 0);
    T_ASSERT(backtest_decision_cache_store(state_db, experiment_id, agent_id, trade_date, &fake_list) == 0);
    free(fake_order.reason);

    T_ASSERT(backtest_decision_cache_is_done(state_db, experiment_id, agent_id, trade_date));
    T_ASSERT(!backtest_checkpoint_is_done(state_db, experiment_id, agent_id, trade_date));

    agent_runner_config_t agent_cfg = agent_runner_config_from_env(agent_id, "neutral");
    budget_state_t budget_state;
    budget_state_init(&budget_state);

    spy_submit_ctx_t submit_spy;
    memset(&submit_spy, 0, sizeof(submit_spy));

    market_snapshot_t snapshot;
    market_snapshot_init(&snapshot, "2026-02-01", "trivial snapshot");

    backtest_day_result_t rc =
        backtest_run_one_day(state_db, experiment_id, agent_id, "TWSE", trade_date, trade_date + 1, &agent_cfg,
                              &budget_state, &snapshot, always_ok_settle_fn, NULL, spy_submit_fn, &submit_spy);

    market_snapshot_free(&snapshot);
    agent_runner_config_free(&agent_cfg);

    T_ASSERT(rc == BACKTEST_DAY_OK);
    T_ASSERT_EQ_I64(submit_spy.call_count, 1);
    T_ASSERT(strcmp(submit_spy.last_ticker, "FAKE_CACHED") == 0); /* proves the cache, not a fresh model call */
    T_ASSERT(backtest_checkpoint_is_done(state_db, experiment_id, agent_id, trade_date));

    sqlite3_close(state_db);
}

/* ---- test 4: budget totals survive a simulated restart --------------------- */

static void test_budget_persistence_round_trips_across_restart(void) {
    sqlite3 *state_db = NULL;
    T_ASSERT(sqlite3_open(":memory:", &state_db) == SQLITE_OK);
    T_ASSERT(backtest_budget_ensure_schema(state_db) == 0);

    const char *experiment_id = "budget-persist-test";
    const char *agent_id = "agent_budget";

    budget_state_t before;
    budget_state_init(&before);
    before.total_cost_usd = 5.25;
    before.request_count = 3;
    T_ASSERT(backtest_budget_save(state_db, experiment_id, agent_id, &before) == 0);

    /* A fresh, zeroed budget_state_t -- exactly what main() would have
     * right after budget_state_init() on a restarted process -- must pick
     * up the previously-persisted totals, not start back at zero. */
    budget_state_t after;
    budget_state_init(&after);
    T_ASSERT_EQ_I64((int64_t)after.total_cost_usd, 0);
    T_ASSERT(backtest_budget_load(state_db, experiment_id, agent_id, &after) == 0);

    T_ASSERT(after.total_cost_usd > 5.24 && after.total_cost_usd < 5.26);
    T_ASSERT_EQ_I64(after.request_count, 3);

    sqlite3_close(state_db);
}

int main(void) {
    test_order_resubmission_is_idempotent();
    test_order_resubmission_with_different_shares_is_rejected();
    test_checkpoint_skips_on_resume_and_preserves_order();
    test_decision_cache_is_used_instead_of_recalling_model();
    test_budget_persistence_round_trips_across_restart();
    printf("test_checkpoint_resume: ALL TESTS PASSED\n");
    return 0;
}
