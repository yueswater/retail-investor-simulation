/*
 * experiment_log.c
 *
 * Depends on libsqlite3 (required by the root CMakeLists.txt via
 * find_package(SQLite3) REQUIRED). The embedded CREATE TABLE statement
 * below is kept in lockstep with sql/experiment_log_schema.sql -- if you
 * change one, change the other.
 */
#include "experiment_log.h"

#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

struct experiment_log_db {
    sqlite3 *handle;
};

static const char *const CREATE_TABLE_SQL =
    "CREATE TABLE IF NOT EXISTS experiment_log ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  experiment_id TEXT NOT NULL,"
    "  agent_id TEXT NOT NULL,"
    "  date TEXT NOT NULL,"
    "  model_id TEXT NOT NULL,"
    "  model_version TEXT,"
    "  prompt_version TEXT NOT NULL,"
    "  input_snapshot_hash TEXT NOT NULL,"
    "  request_id TEXT,"
    "  raw_response TEXT,"
    "  parsed_response TEXT,"
    "  reasoning_effort TEXT NOT NULL,"
    "  input_tokens INTEGER NOT NULL DEFAULT 0,"
    "  output_tokens INTEGER NOT NULL DEFAULT 0,"
    "  total_cost REAL NOT NULL DEFAULT 0.0,"
    "  latency_ms INTEGER NOT NULL DEFAULT 0,"
    "  retry_count INTEGER NOT NULL DEFAULT 0,"
    "  status TEXT NOT NULL CHECK (status IN ("
    "    'OK','DRY_RUN','API_ERROR','TIMEOUT','JSON_PARSE_ERROR','SCHEMA_INVALID',"
    "    'REFUSAL','TRUNCATED','BUDGET_EXCEEDED','MISSING_API_KEY','LOCAL_ERROR'"
    "  )),"
    "  created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_experiment_log_experiment_id ON experiment_log (experiment_id);"
    "CREATE INDEX IF NOT EXISTS idx_experiment_log_agent_date ON experiment_log (agent_id, date);"
    "CREATE INDEX IF NOT EXISTS idx_experiment_log_status ON experiment_log (status);";

void experiment_log_record_init(experiment_log_record_t *rec) { memset(rec, 0, sizeof(*rec)); }

void experiment_log_record_free(experiment_log_record_t *rec) {
    if (rec == NULL) {
        return;
    }
    free(rec->experiment_id);
    free(rec->agent_id);
    free(rec->date);
    free(rec->model_id);
    free(rec->model_version);
    free(rec->prompt_version);
    free(rec->input_snapshot_hash);
    free(rec->request_id);
    free(rec->raw_response);
    free(rec->parsed_response);
    free(rec->reasoning_effort);
    free(rec->status);
    memset(rec, 0, sizeof(*rec));
}

experiment_log_db_t *experiment_log_open(const char *db_path) {
    sqlite3 *handle = NULL;
    if (sqlite3_open(db_path, &handle) != SQLITE_OK) {
        if (handle != NULL) {
            sqlite3_close(handle);
        }
        return NULL;
    }
    /* Many backtest_runner processes (fleet_runner) append to the same
     * file: wait up to 15 s for another writer's lock instead of failing
     * with SQLITE_BUSY. */
    sqlite3_busy_timeout(handle, 15000);

    char *errmsg = NULL;
    if (sqlite3_exec(handle, CREATE_TABLE_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
        sqlite3_free(errmsg);
        sqlite3_close(handle);
        return NULL;
    }

    experiment_log_db_t *db = (experiment_log_db_t *)malloc(sizeof(experiment_log_db_t));
    if (db == NULL) {
        sqlite3_close(handle);
        return NULL;
    }
    db->handle = handle;
    return db;
}

static int bind_text_or_null(sqlite3_stmt *stmt, int index, const char *value) {
    if (value == NULL) {
        return sqlite3_bind_null(stmt, index);
    }
    return sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT);
}

int experiment_log_write(experiment_log_db_t *db, const experiment_log_record_t *rec) {
    if (db == NULL || db->handle == NULL) {
        return -1;
    }

    static const char *const INSERT_SQL =
        "INSERT INTO experiment_log ("
        "  experiment_id, agent_id, date, model_id, model_version, prompt_version,"
        "  input_snapshot_hash, request_id, raw_response, parsed_response,"
        "  reasoning_effort, input_tokens, output_tokens, total_cost, latency_ms,"
        "  retry_count, status"
        ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db->handle, INSERT_SQL, -1, &stmt, NULL) != SQLITE_OK) {
        return -1;
    }

    int rc = SQLITE_OK;
    rc |= bind_text_or_null(stmt, 1, rec->experiment_id);
    rc |= bind_text_or_null(stmt, 2, rec->agent_id);
    rc |= bind_text_or_null(stmt, 3, rec->date);
    rc |= bind_text_or_null(stmt, 4, rec->model_id);
    rc |= bind_text_or_null(stmt, 5, rec->model_version);
    rc |= bind_text_or_null(stmt, 6, rec->prompt_version);
    rc |= bind_text_or_null(stmt, 7, rec->input_snapshot_hash);
    rc |= bind_text_or_null(stmt, 8, rec->request_id);
    rc |= bind_text_or_null(stmt, 9, rec->raw_response);
    rc |= bind_text_or_null(stmt, 10, rec->parsed_response);
    rc |= bind_text_or_null(stmt, 11, rec->reasoning_effort);
    rc |= sqlite3_bind_int64(stmt, 12, (sqlite3_int64)rec->input_tokens);
    rc |= sqlite3_bind_int64(stmt, 13, (sqlite3_int64)rec->output_tokens);
    rc |= sqlite3_bind_double(stmt, 14, rec->total_cost);
    rc |= sqlite3_bind_int64(stmt, 15, (sqlite3_int64)rec->latency_ms);
    rc |= sqlite3_bind_int(stmt, 16, rec->retry_count);
    rc |= bind_text_or_null(stmt, 17, rec->status);

    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }

    int step_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    return (step_rc == SQLITE_DONE) ? 0 : -1;
}

void experiment_log_close(experiment_log_db_t *db) {
    if (db == NULL) {
        return;
    }
    if (db->handle != NULL) {
        sqlite3_close(db->handle);
    }
    free(db);
}
