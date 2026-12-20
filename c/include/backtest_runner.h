/*
 * backtest_runner.h
 *
 * Phase 5 daily decision loop (spec section 5.1) and its checkpoint/resume
 * bookkeeping (spec section: "重跑相同實驗能復原資料、設定及每次輸出").
 *
 * This module is deliberately transport-agnostic: it knows the SHAPE of
 * "settle T, then ask the agent, then submit whatever it decided" but
 * never opens a socket or a bankcore sqlite3* handle itself. That is what
 * backtest_settle_fn_t / backtest_submit_order_fn_t are for:
 *   - apps/backtest_runner.c's main() supplies HTTP-backed
 *     implementations (libcurl calls into bank_server, a SEPARATE process
 *     -- spec section 0 requires the bank and the agent/orchestrator to be
 *     different processes).
 *   - tests/test_checkpoint_resume.c supplies direct bankcore-call
 *     implementations against an in-memory database, so the
 *     checkpoint/idempotency guarantees can be unit-tested in milliseconds
 *     without sockets or a running server.
 * Both wrap the exact same underlying operations (order_submit /
 * broker_run_settlement, whether called directly or via HTTP), so a test
 * that passes with the direct implementation is testing the same
 * invariants the real HTTP path relies on.
 *
 * Checkpoint storage: a small, dedicated SQLite database (NOT
 * data/market.sqlite, which python/etl/load_market_sqlite.py freely
 * overwrites on every re-run, and NOT the bank's own database, which only
 * bank_server ever opens) -- see apps/backtest_runner.c's top comment
 * for the exact default path. backtest_checkpoint_ensure_schema() creates
 * the table on demand in whatever sqlite3* handle the caller opened.
 */
#ifndef AI_TRADING_BACKTEST_RUNNER_H
#define AI_TRADING_BACKTEST_RUNNER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <sqlite3.h>

#include "agent_runner.h"
#include "budget.h"
#include "order.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- checkpoint table ------------------------------------------------------ */

int backtest_checkpoint_ensure_schema(sqlite3 *state_db);

bool backtest_checkpoint_is_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date);

int backtest_checkpoint_mark_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date);

/* ---- deterministic idempotency key ----------------------------------------- */

/* client_order_id = f(experiment_id, agent_id, trade_date, ticker, side),
 * nothing else -- so re-running the same (experiment, agent, day) always
 * produces byte-identical order identifiers, which is what lets
 * order_submit()'s own idempotent-retry path (see order.h) absorb a
 * resubmission after a crash/restart without creating a duplicate order or
 * double-charging cash. */
void backtest_make_client_order_id(char *out, size_t out_size, const char *experiment_id,
                                    const char *agent_id, int64_t trade_date, const char *ticker,
                                    order_side_t side);

/* ---- decision cache (crash-recovery for the LLM call itself) --------------- */

/* Problem this closes: backtest_checkpoint only marks a day "done" AFTER
 * settlement + decision + every order submission has completed. If the
 * process crashes after agent_runner_run_once() has already produced a
 * (possibly paid) decision but BEFORE the checkpoint write, re-running
 * that day on restart would call the model a SECOND time for the exact
 * same day -- silently doubling the cost of that one decision once
 * DRY_RUN is ever turned off. This cache persists whatever decision was
 * obtained (including a valid, zero-order HOLD) the moment it is
 * obtained, so a resumed run reuses it instead of re-asking the model. */

int backtest_decision_cache_ensure_schema(sqlite3 *state_db);

bool backtest_decision_cache_is_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                      int64_t trade_date);

/* Persists `orders` (count may legitimately be 0 -- a valid HOLD) as the
 * decision already obtained for this (experiment, agent, day). Must be
 * called BEFORE any order from it is submitted to the bank, immediately
 * after the model call itself succeeds (status OK or DRY_RUN) -- never
 * for a failed call (nothing to cache). Returns 0 on success. */
int backtest_decision_cache_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date, const pending_order_list_t *orders);

/* Loads a previously-stored decision into a freshly allocated list (free
 * with pending_order_list_free()). Only meaningful when
 * backtest_decision_cache_is_done() was true for the same key. Returns 0
 * on success. */
int backtest_decision_cache_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date, pending_order_list_t *out);

/* ---- budget persistence (so MAX_TOTAL_COST_USD survives a restart) --------- */

/* budget_state_t normally lives only in process memory, reset to zero on
 * every restart (see budget_state_init()). Without persistence, a crash
 * partway through a long backtest forgets however much was already spent,
 * and MAX_TOTAL_COST_USD can no longer enforce a true cumulative ceiling
 * across restarts of the same experiment. */

int backtest_budget_ensure_schema(sqlite3 *state_db);

/* Overwrites state->total_cost_usd / state->request_count with whatever
 * was last persisted for (experiment_id, agent_id), if anything was. A
 * fresh experiment with no prior row leaves *state untouched (still at
 * whatever budget_state_init() set, typically all zero). Never touches
 * in_flight_count -- that is meaningless across a process restart. */
int backtest_budget_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          budget_state_t *state);

/* Flushes the current cumulative totals to state_db. A pure overwrite
 * (never incremental), so it is always safe/cheap to call again, including
 * right after every single decision attempt whether it succeeded or
 * failed. */
int backtest_budget_save(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          const budget_state_t *state);

/* ---- initial capital record -------------------------------------------------- */

/* The starting capital each (experiment_id, agent_id) was first run with
 * (see include/agent_capital.h). A resumed run that resolves a different
 * amount, e.g. because CAPITAL_TABLE_PATH was set on the first start and
 * not on the second, would report its return against the wrong base, so
 * apps/backtest_runner.c stops instead. capital_table_path is kept for
 * audit; "" means the control setting. */
int backtest_capital_ensure_schema(sqlite3 *state_db);

/* INSERT OR IGNORE: never overwrites an existing row. Returns 0 on
 * success, -1 on error. Requires backtest_capital_ensure_schema(). */
int backtest_capital_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                           int64_t initial_capital_scaled, const char *capital_table_path);

/* Returns 1 and sets *out_scaled when a row exists, 0 when none does
 * (*out_scaled untouched), -1 on error. */
int backtest_capital_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          int64_t *out_scaled);

typedef enum {
    BACKTEST_CAPITAL_RECORDED = 0, /* no earlier row: resolved_scaled is now stored */
    BACKTEST_CAPITAL_UNCHANGED,    /* earlier row equals resolved_scaled */
    BACKTEST_CAPITAL_CHANGED,      /* earlier row differs: the caller must not continue */
    BACKTEST_CAPITAL_DB_ERROR
} backtest_capital_check_t;

/* The startup decision: ensures the schema, then records resolved_scaled
 * on the first start or compares it with the stored value on a resume.
 * *stored_scaled_out (when non-NULL) receives the value now on record,
 * except on BACKTEST_CAPITAL_DB_ERROR. */
backtest_capital_check_t backtest_capital_record_or_check(sqlite3 *state_db, const char *experiment_id,
                                                          const char *agent_id, int64_t resolved_scaled,
                                                          const char *capital_table_path,
                                                          int64_t *stored_scaled_out);

/* ---- transport seams -------------------------------------------------------- */

/* Decision notes and prompt log (both in the backtest state DB, so they
 * are reset together with the checkpoint and stay consistent with the
 * bank ledger of the same run).
 *
 * backtest_decision_note: the agent's own hold_reason on a day it placed
 * no orders. Shown back to it on later days by snapshot_builder.
 * backtest_prompt_log: the exact snapshot text the agent was shown on each
 * decided day, for audit ("what did it know when it traded?").
 * backtest_system_prompt_log: the exact system prompt each agent ran with
 * (the other half of "what precisely was sent to the model"), keyed by its
 * fnv1a64 hash. */
int backtest_notes_ensure_schema(sqlite3 *state_db);
int backtest_decision_note_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date, const char *hold_reason);
/* Heap string (caller frees) or NULL when there is no note. */
char *backtest_decision_note_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date);
int backtest_prompt_log_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                               int64_t trade_date, const char *prompt_profile, const char *snapshot_text);
/* Records `system_prompt` for (experiment_id, agent_id) unless a row with
 * the same hash already exists (INSERT OR IGNORE): a resumed run with an
 * unchanged prompt adds nothing, a changed prompt adds a second row and
 * never overwrites the first. Requires backtest_notes_ensure_schema().
 * Returns 0 on success, -1 on error. */
int backtest_system_prompt_log_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                      const char *prompt_profile, const char *system_prompt);

/* Must trigger settlement for `settlement_date` (optionally scoped to
 * `market`; NULL means all markets) and return 0 on success, nonzero on
 * failure. Implementations: HTTP POST /admin/settle (real run) or a direct
 * broker_run_settlement() call (tests). */
typedef int (*backtest_settle_fn_t)(void *settle_ctx, const char *market, int64_t settlement_date);

/* Must submit exactly one order and return 0 on success, nonzero on
 * failure (a failure here means "the submission attempt itself failed",
 * e.g. a network error or a bank-side rejection -- both are logged by the
 * caller and do not abort the rest of the day's orders).
 * Implementations: HTTP POST /orders (real run) or a direct order_submit()
 * call (tests). */
typedef int (*backtest_submit_order_fn_t)(void *submit_ctx, const char *client_order_id,
                                           const char *ticker, const char *market, order_side_t side,
                                           int64_t shares, int64_t trade_date, int64_t settlement_date);

typedef enum {
    BACKTEST_DAY_OK = 0,              /* settlement + decision + submissions all attempted */
    BACKTEST_DAY_SKIPPED_CHECKPOINT,  /* trade_date already checkpointed done; nothing re-executed */
    BACKTEST_DAY_ERR,                 /* settle_fn (after retries) or DB bookkeeping failed */
    BACKTEST_DAY_DECISION_FAILED      /* the model call itself failed (API error/budget/schema) --
                                        * deliberately NOT checkpointed, so a later run retries this
                                        * day's decision rather than silently treating the failure as
                                        * a permanently-decided HOLD (spec: API failure must never
                                        * silently become a HOLD). */
} backtest_day_result_t;

/* Runs exactly one day of the decision loop for one agent. See the
 * top-of-file comment for the step-by-step description. budget_state is
 * mutated in place across calls, exactly as agent_runner_run_once()
 * documents (cumulative budget enforcement across the whole backtest).
 * The caller is responsible for seeding budget_state from
 * backtest_budget_load() once at startup if it wants that enforcement to
 * survive a restart -- this function only ever calls
 * backtest_budget_save() to flush it back out, never loads it itself. */
backtest_day_result_t backtest_run_one_day(sqlite3 *state_db, const char *experiment_id,
                                            const char *agent_id, const char *market,
                                            int64_t trade_date, int64_t next_trading_date,
                                            const agent_runner_config_t *agent_cfg,
                                            budget_state_t *budget_state, const market_snapshot_t *snapshot,
                                            backtest_settle_fn_t settle_fn, void *settle_ctx,
                                            backtest_submit_order_fn_t submit_fn, void *submit_ctx);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_BACKTEST_RUNNER_H */
