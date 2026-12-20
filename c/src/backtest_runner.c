#include "backtest_runner.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hashutil.h"

/* How many times backtest_run_one_day retries settle_fn before giving up
 * on a day (BACKTEST_DAY_ERR), and how long it sleeps between attempts.
 * This absorbs a transient network hiccup in the HTTP-backed settle_fn
 * (apps/backtest_runner.c's http_settle_fn) without leaving yesterday's
 * orders stuck PENDING forever just because one POST /admin/settle call
 * failed once. */
#define BACKTEST_SETTLE_MAX_ATTEMPTS 3
#define BACKTEST_SETTLE_RETRY_DELAY_SEC 1

static char *local_strdup(const char *s) {
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (copy != NULL) memcpy(copy, s, len + 1);
    return copy;
}

int backtest_checkpoint_ensure_schema(sqlite3 *state_db) {
    const char *sql =
        "CREATE TABLE IF NOT EXISTS backtest_checkpoint ("
        "  experiment_id TEXT NOT NULL,"
        "  agent_id      TEXT NOT NULL,"
        "  trade_date    INTEGER NOT NULL,"
        "  status        TEXT NOT NULL DEFAULT 'done',"
        "  created_at    INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, trade_date)"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(state_db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        if (errmsg) {
            fprintf(stderr, "backtest_checkpoint_ensure_schema: %s\n", errmsg);
            sqlite3_free(errmsg);
        }
        return -1;
    }
    return 0;
}

bool backtest_checkpoint_is_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date) {
    const char *sql =
        "SELECT 1 FROM backtest_checkpoint WHERE experiment_id = ? AND agent_id = ? AND trade_date = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    bool found = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return found;
}

int backtest_checkpoint_mark_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date) {
    const char *sql =
        "INSERT OR REPLACE INTO backtest_checkpoint (experiment_id, agent_id, trade_date, status, created_at) "
        "VALUES (?, ?, ?, 'done', ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    sqlite3_bind_int64(stmt, 4, (int64_t)time(NULL));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

void backtest_make_client_order_id(char *out, size_t out_size, const char *experiment_id,
                                    const char *agent_id, int64_t trade_date, const char *ticker,
                                    order_side_t side) {
    snprintf(out, out_size, "%s-%s-%lld-%s-%s", experiment_id, agent_id, (long long)trade_date, ticker,
              side == ORDER_SIDE_BUY ? "BUY" : "SELL");
}

/* ---- decision cache --------------------------------------------------------- */

int backtest_decision_cache_ensure_schema(sqlite3 *state_db) {
    const char *sql =
        "CREATE TABLE IF NOT EXISTS backtest_decision_cache ("
        "  experiment_id TEXT NOT NULL,"
        "  agent_id      TEXT NOT NULL,"
        "  trade_date    INTEGER NOT NULL,"
        "  order_index   INTEGER NOT NULL,"
        "  market        TEXT NOT NULL,"
        "  ticker        TEXT NOT NULL,"
        "  side          TEXT NOT NULL,"
        "  shares        INTEGER NOT NULL,"
        "  reason        TEXT NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, trade_date, order_index)"
        ");"
        "CREATE TABLE IF NOT EXISTS backtest_decision_cache_done ("
        "  experiment_id TEXT NOT NULL,"
        "  agent_id      TEXT NOT NULL,"
        "  trade_date    INTEGER NOT NULL,"
        "  decided_at    INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, trade_date)"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(state_db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        if (errmsg) {
            fprintf(stderr, "backtest_decision_cache_ensure_schema: %s\n", errmsg);
            sqlite3_free(errmsg);
        }
        return -1;
    }
    return 0;
}

bool backtest_decision_cache_is_done(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                      int64_t trade_date) {
    const char *sql =
        "SELECT 1 FROM backtest_decision_cache_done WHERE experiment_id = ? AND agent_id = ? AND trade_date = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    bool found = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return found;
}

int backtest_decision_cache_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date, const pending_order_list_t *orders) {
    if (sqlite3_exec(state_db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return -1;

    int ok = 1;
    {
        const char *del_sql =
            "DELETE FROM backtest_decision_cache WHERE experiment_id=? AND agent_id=? AND trade_date=?;";
        sqlite3_stmt *stmt = NULL;
        ok = (sqlite3_prepare_v2(state_db, del_sql, -1, &stmt, NULL) == SQLITE_OK);
        if (ok) {
            sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, trade_date);
            ok = (sqlite3_step(stmt) == SQLITE_DONE);
        }
        sqlite3_finalize(stmt);
    }

    const char *ins_sql =
        "INSERT INTO backtest_decision_cache (experiment_id, agent_id, trade_date, order_index, market, "
        "ticker, side, shares, reason) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";
    for (size_t i = 0; ok && i < orders->count; i++) {
        const pending_order_t *o = &orders->orders[i];
        sqlite3_stmt *stmt = NULL;
        ok = (sqlite3_prepare_v2(state_db, ins_sql, -1, &stmt, NULL) == SQLITE_OK);
        if (ok) {
            sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, trade_date);
            sqlite3_bind_int64(stmt, 4, (int64_t)i);
            sqlite3_bind_text(stmt, 5, o->market, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 6, o->ticker, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 7, o->action == DECISION_ACTION_BUY ? "BUY" : "SELL", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 8, (int64_t)o->shares);
            sqlite3_bind_text(stmt, 9, o->reason ? o->reason : "", -1, SQLITE_TRANSIENT);
            ok = (sqlite3_step(stmt) == SQLITE_DONE);
        }
        sqlite3_finalize(stmt);
    }

    if (ok) {
        const char *done_sql =
            "INSERT OR REPLACE INTO backtest_decision_cache_done (experiment_id, agent_id, trade_date, "
            "decided_at) VALUES (?, ?, ?, ?);";
        sqlite3_stmt *stmt = NULL;
        ok = (sqlite3_prepare_v2(state_db, done_sql, -1, &stmt, NULL) == SQLITE_OK);
        if (ok) {
            sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, trade_date);
            sqlite3_bind_int64(stmt, 4, (int64_t)time(NULL));
            ok = (sqlite3_step(stmt) == SQLITE_DONE);
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_exec(state_db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
    return ok ? 0 : -1;
}

int backtest_decision_cache_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date, pending_order_list_t *out) {
    pending_order_list_init(out);
    const char *sql =
        "SELECT market, ticker, side, shares, reason FROM backtest_decision_cache "
        "WHERE experiment_id = ? AND agent_id = ? AND trade_date = ? ORDER BY order_index ASC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);

    pending_order_t *orders = NULL;
    size_t count = 0, cap = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count >= cap) {
            size_t new_cap = (cap == 0) ? 4 : cap * 2;
            pending_order_t *grown = (pending_order_t *)realloc(orders, new_cap * sizeof(pending_order_t));
            if (!grown) {
                sqlite3_finalize(stmt);
                for (size_t i = 0; i < count; i++) free(orders[i].reason);
                free(orders);
                return -1;
            }
            orders = grown;
            cap = new_cap;
        }
        pending_order_t *dst = &orders[count];
        memset(dst, 0, sizeof(*dst));
        const char *market = (const char *)sqlite3_column_text(stmt, 0);
        const char *ticker = (const char *)sqlite3_column_text(stmt, 1);
        const char *side = (const char *)sqlite3_column_text(stmt, 2);
        strncpy(dst->market, market ? market : "", sizeof(dst->market) - 1);
        strncpy(dst->ticker, ticker ? ticker : "", sizeof(dst->ticker) - 1);
        dst->action = (side && strcmp(side, "BUY") == 0) ? DECISION_ACTION_BUY : DECISION_ACTION_SELL;
        dst->shares = (long)sqlite3_column_int64(stmt, 3);
        const char *reason = (const char *)sqlite3_column_text(stmt, 4);
        dst->reason = local_strdup(reason ? reason : "");
        count++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        for (size_t i = 0; i < count; i++) free(orders[i].reason);
        free(orders);
        return -1;
    }

    out->orders = orders;
    out->count = count;
    return 0;
}

/* ---- decision notes and prompt log ---------------------------------------------- */

int backtest_notes_ensure_schema(sqlite3 *state_db) {
    const char *sql =
        "CREATE TABLE IF NOT EXISTS backtest_decision_note ("
        "  experiment_id TEXT NOT NULL,"
        "  agent_id      TEXT NOT NULL,"
        "  trade_date    INTEGER NOT NULL,"
        "  hold_reason   TEXT NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, trade_date)"
        ");"
        "CREATE TABLE IF NOT EXISTS backtest_prompt_log ("
        "  experiment_id  TEXT NOT NULL,"
        "  agent_id       TEXT NOT NULL,"
        "  trade_date     INTEGER NOT NULL,"
        "  prompt_profile TEXT NOT NULL,"
        "  snapshot_text  TEXT NOT NULL,"
        "  created_at     INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, trade_date)"
        ");"
        /* The hash is part of the key so a changed prompt adds a row
         * instead of overwriting the record of what earlier days ran with. */
        "CREATE TABLE IF NOT EXISTS backtest_system_prompt_log ("
        "  experiment_id      TEXT NOT NULL,"
        "  agent_id           TEXT NOT NULL,"
        "  prompt_profile     TEXT NOT NULL,"
        "  system_prompt_hash TEXT NOT NULL,"
        "  system_prompt      TEXT NOT NULL,"
        "  first_seen_at      INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id, system_prompt_hash)"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(state_db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        if (errmsg) {
            fprintf(stderr, "backtest_notes_ensure_schema: %s\n", errmsg);
            sqlite3_free(errmsg);
        }
        return -1;
    }
    return 0;
}

int backtest_decision_note_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                  int64_t trade_date, const char *hold_reason) {
    const char *sql =
        "INSERT OR REPLACE INTO backtest_decision_note (experiment_id, agent_id, trade_date, hold_reason) "
        "VALUES (?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    sqlite3_bind_text(stmt, 4, hold_reason ? hold_reason : "", -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

char *backtest_decision_note_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                   int64_t trade_date) {
    const char *sql =
        "SELECT hold_reason FROM backtest_decision_note WHERE experiment_id = ? AND agent_id = ? AND trade_date = ?;";
    sqlite3_stmt *stmt = NULL;
    /* A state DB created before this table existed simply has no notes. */
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    char *out = NULL;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *text = (const char *)sqlite3_column_text(stmt, 0);
        if (text) out = local_strdup(text);
    }
    sqlite3_finalize(stmt);
    return out;
}

int backtest_prompt_log_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                               int64_t trade_date, const char *prompt_profile, const char *snapshot_text) {
    const char *sql =
        "INSERT OR REPLACE INTO backtest_prompt_log (experiment_id, agent_id, trade_date, prompt_profile, "
        "snapshot_text, created_at) VALUES (?, ?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, trade_date);
    sqlite3_bind_text(stmt, 4, prompt_profile ? prompt_profile : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, snapshot_text ? snapshot_text : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, (int64_t)time(NULL));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int backtest_system_prompt_log_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                                      const char *prompt_profile, const char *system_prompt) {
    if (system_prompt == NULL) return -1;
    char hash_hex[17];
    fnv1a64_hex(system_prompt, hash_hex, sizeof(hash_hex));
    /* OR IGNORE: a resumed run with the same prompt keeps the original
     * first_seen_at and adds nothing. */
    const char *sql =
        "INSERT OR IGNORE INTO backtest_system_prompt_log (experiment_id, agent_id, prompt_profile, "
        "system_prompt_hash, system_prompt, first_seen_at) VALUES (?, ?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, prompt_profile ? prompt_profile : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, hash_hex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, system_prompt, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, (int64_t)time(NULL));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

/* ---- budget persistence ------------------------------------------------------ */

int backtest_budget_ensure_schema(sqlite3 *state_db) {
    const char *sql =
        "CREATE TABLE IF NOT EXISTS backtest_budget_state ("
        "  experiment_id  TEXT NOT NULL,"
        "  agent_id       TEXT NOT NULL,"
        "  total_cost_usd REAL NOT NULL,"
        "  request_count  INTEGER NOT NULL,"
        "  updated_at     INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id)"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(state_db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        if (errmsg) {
            fprintf(stderr, "backtest_budget_ensure_schema: %s\n", errmsg);
            sqlite3_free(errmsg);
        }
        return -1;
    }
    return 0;
}

int backtest_budget_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          budget_state_t *state) {
    const char *sql =
        "SELECT total_cost_usd, request_count FROM backtest_budget_state WHERE experiment_id = ? AND agent_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        state->total_cost_usd = sqlite3_column_double(stmt, 0);
        state->request_count = (long)sqlite3_column_int64(stmt, 1);
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_ROW || rc == SQLITE_DONE) ? 0 : -1;
}

int backtest_budget_save(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          const budget_state_t *state) {
    const char *sql =
        "INSERT INTO backtest_budget_state (experiment_id, agent_id, total_cost_usd, request_count, updated_at) "
        "VALUES (?, ?, ?, ?, ?) "
        "ON CONFLICT(experiment_id, agent_id) DO UPDATE SET "
        "total_cost_usd = excluded.total_cost_usd, request_count = excluded.request_count, "
        "updated_at = excluded.updated_at;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 3, state->total_cost_usd);
    sqlite3_bind_int64(stmt, 4, (int64_t)state->request_count);
    sqlite3_bind_int64(stmt, 5, (int64_t)time(NULL));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

/* ---- initial capital record --------------------------------------------------- */

int backtest_capital_ensure_schema(sqlite3 *state_db) {
    const char *sql =
        "CREATE TABLE IF NOT EXISTS backtest_initial_capital ("
        "  experiment_id          TEXT NOT NULL,"
        "  agent_id               TEXT NOT NULL,"
        "  initial_capital_scaled INTEGER NOT NULL,"
        "  capital_table_path     TEXT NOT NULL,"
        "  recorded_at            INTEGER NOT NULL,"
        "  PRIMARY KEY (experiment_id, agent_id)"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(state_db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        if (errmsg) {
            fprintf(stderr, "backtest_capital_ensure_schema: %s\n", errmsg);
            sqlite3_free(errmsg);
        }
        return -1;
    }
    return 0;
}

int backtest_capital_store(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                           int64_t initial_capital_scaled, const char *capital_table_path) {
    /* OR IGNORE: the first recorded value is the reference for every later
     * resume and must never be overwritten. */
    const char *sql =
        "INSERT OR IGNORE INTO backtest_initial_capital (experiment_id, agent_id, initial_capital_scaled, "
        "capital_table_path, recorded_at) VALUES (?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, initial_capital_scaled);
    sqlite3_bind_text(stmt, 4, capital_table_path ? capital_table_path : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, (int64_t)time(NULL));
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int backtest_capital_load(sqlite3 *state_db, const char *experiment_id, const char *agent_id,
                          int64_t *out_scaled) {
    const char *sql =
        "SELECT initial_capital_scaled FROM backtest_initial_capital WHERE experiment_id = ? AND agent_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(state_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, experiment_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, agent_id, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    int result = -1;
    if (rc == SQLITE_ROW) {
        *out_scaled = sqlite3_column_int64(stmt, 0);
        result = 1;
    } else if (rc == SQLITE_DONE) {
        result = 0;
    }
    sqlite3_finalize(stmt);
    return result;
}

backtest_capital_check_t backtest_capital_record_or_check(sqlite3 *state_db, const char *experiment_id,
                                                          const char *agent_id, int64_t resolved_scaled,
                                                          const char *capital_table_path,
                                                          int64_t *stored_scaled_out) {
    if (backtest_capital_ensure_schema(state_db) != 0) return BACKTEST_CAPITAL_DB_ERROR;
    int64_t stored = 0;
    int found = backtest_capital_load(state_db, experiment_id, agent_id, &stored);
    if (found < 0) return BACKTEST_CAPITAL_DB_ERROR;
    if (found == 0) {
        if (backtest_capital_store(state_db, experiment_id, agent_id, resolved_scaled, capital_table_path) != 0) {
            return BACKTEST_CAPITAL_DB_ERROR;
        }
        if (stored_scaled_out != NULL) *stored_scaled_out = resolved_scaled;
        return BACKTEST_CAPITAL_RECORDED;
    }
    if (stored_scaled_out != NULL) *stored_scaled_out = stored;
    return (stored == resolved_scaled) ? BACKTEST_CAPITAL_UNCHANGED : BACKTEST_CAPITAL_CHANGED;
}

backtest_day_result_t backtest_run_one_day(sqlite3 *state_db, const char *experiment_id,
                                            const char *agent_id, const char *market,
                                            int64_t trade_date, int64_t next_trading_date,
                                            const agent_runner_config_t *agent_cfg,
                                            budget_state_t *budget_state, const market_snapshot_t *snapshot,
                                            backtest_settle_fn_t settle_fn, void *settle_ctx,
                                            backtest_submit_order_fn_t submit_fn, void *submit_ctx) {
    if (backtest_checkpoint_ensure_schema(state_db) != 0) return BACKTEST_DAY_ERR;
    if (backtest_decision_cache_ensure_schema(state_db) != 0) return BACKTEST_DAY_ERR;
    if (backtest_budget_ensure_schema(state_db) != 0) return BACKTEST_DAY_ERR;
    if (backtest_notes_ensure_schema(state_db) != 0) return BACKTEST_DAY_ERR;

    if (backtest_checkpoint_is_done(state_db, experiment_id, agent_id, trade_date)) {
        return BACKTEST_DAY_SKIPPED_CHECKPOINT;
    }

    /* Step 1: settle anything placed on a prior day whose settlement_date
     * is today. On the very first backtest day there is nothing pending
     * yet, so this is a harmless no-op. Retried a bounded number of times
     * to absorb a transient failure in an HTTP-backed settle_fn rather
     * than leaving yesterday's orders stuck PENDING after one hiccup. */
    int settle_rc = -1;
    for (int attempt = 0; attempt < BACKTEST_SETTLE_MAX_ATTEMPTS; attempt++) {
        settle_rc = settle_fn(settle_ctx, market, trade_date);
        if (settle_rc == 0) break;
        if (attempt + 1 < BACKTEST_SETTLE_MAX_ATTEMPTS) {
            fprintf(stderr,
                    "backtest_run_one_day: settle_fn failed for settlement_date=%lld "
                    "(attempt %d/%d), retrying...\n",
                    (long long)trade_date, attempt + 1, BACKTEST_SETTLE_MAX_ATTEMPTS);
            sleep(BACKTEST_SETTLE_RETRY_DELAY_SEC);
        }
    }
    if (settle_rc != 0) {
        fprintf(stderr, "backtest_run_one_day: settle_fn failed for settlement_date=%lld after %d attempt(s)\n",
                (long long)trade_date, BACKTEST_SETTLE_MAX_ATTEMPTS);
        return BACKTEST_DAY_ERR;
    }

    /* Step 2: obtain today's decision -- reusing a cached one from a prior
     * crashed attempt if present, so a resumed run never re-asks the
     * model (and never re-spends budget) for a day it already
     * successfully decided. */
    pending_order_list_t orders_to_submit;
    pending_order_list_init(&orders_to_submit);

    if (backtest_decision_cache_is_done(state_db, experiment_id, agent_id, trade_date)) {
        if (backtest_decision_cache_load(state_db, experiment_id, agent_id, trade_date, &orders_to_submit) != 0) {
            return BACKTEST_DAY_ERR;
        }
    } else {
        /* DRY_RUN (the only mode this phase ever runs in -- see agent_cfg's
         * construction in apps/backtest_runner.c) always returns a fixed
         * HOLD with zero orders, by openai_client.c's design; this whole
         * branch still runs exactly as it would for a real call, it just
         * always takes the "succeeded with zero orders" path below. */
        agent_run_result_t result = agent_runner_run_once(agent_cfg, budget_state, snapshot, NULL, NULL);

        /* Flush budget totals immediately, regardless of outcome -- a
         * pure overwrite, so even if everything after this line crashes,
         * whatever was already spent on this call is not forgotten on
         * resume. */
        backtest_budget_save(state_db, experiment_id, agent_id, budget_state);

        if (result.status != OPENAI_STATUS_OK && result.status != OPENAI_STATUS_DRY_RUN) {
            /* The call itself did not succeed: do NOT cache anything and
             * do NOT mark the checkpoint done. A future run must retry
             * this day's decision rather than silently treating the
             * failure as a permanently-decided HOLD. */
            fprintf(stderr, "backtest_run_one_day: decision call failed for trade_date=%lld: %s\n",
                    (long long)trade_date, result.error_message ? result.error_message : "(no message)");
            agent_run_result_free(&result);
            return BACKTEST_DAY_DECISION_FAILED;
        }

        /* Succeeded (OK or DRY_RUN) -- persist the decision (possibly
         * zero orders, a valid HOLD) BEFORE submitting anything, so a
         * crash during submission also resumes from the cache instead of
         * re-asking the model. */
        if (backtest_decision_cache_store(state_db, experiment_id, agent_id, trade_date,
                                           &result.pending_orders) != 0) {
            agent_run_result_free(&result);
            return BACKTEST_DAY_ERR;
        }

        /* Keep the agent's own explanation for a no-order day, so the next
         * days' snapshots can show it what it decided and why. Best
         * effort: losing a note must not fail the trading day. */
        if (result.pending_orders.count == 0) {
            backtest_decision_note_store(state_db, experiment_id, agent_id, trade_date, result.hold_reason);
        }

        /* Move result.pending_orders into orders_to_submit (no extra copy)
         * and neutralize the source so agent_run_result_free() below does
         * not double-free it. */
        orders_to_submit = result.pending_orders;
        pending_order_list_init(&result.pending_orders);
        agent_run_result_free(&result);
    }

    for (size_t i = 0; i < orders_to_submit.count; i++) {
        const pending_order_t *o = &orders_to_submit.orders[i];
        order_side_t side = (o->action == DECISION_ACTION_BUY) ? ORDER_SIDE_BUY : ORDER_SIDE_SELL;

        char client_order_id[192];
        backtest_make_client_order_id(client_order_id, sizeof(client_order_id), experiment_id, agent_id,
                                       trade_date, o->ticker, side);

        int src = submit_fn(submit_ctx, client_order_id, o->ticker, o->market, side, (int64_t)o->shares,
                             trade_date, next_trading_date);
        if (src != 0) {
            fprintf(stderr,
                    "backtest_run_one_day: submit_fn failed for %s %s on trade_date=%lld "
                    "(client_order_id=%s) -- continuing with remaining orders\n",
                    o->ticker, o->market, (long long)trade_date, client_order_id);
        }
    }

    pending_order_list_free(&orders_to_submit);

    if (backtest_checkpoint_mark_done(state_db, experiment_id, agent_id, trade_date) != 0) {
        return BACKTEST_DAY_ERR;
    }
    return BACKTEST_DAY_OK;
}
