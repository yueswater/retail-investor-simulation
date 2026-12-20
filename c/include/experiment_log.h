/*
 * experiment_log.h
 *
 * SQLite-backed append-only log of every model call made during a
 * research run, matching sql/experiment_log_schema.sql. This is a
 * dedicated database, separate from the banking ledger's
 * sql/banking_schema.sql -- never share a connection or a file with the
 * banking module.
 *
 * The handle is exposed as an opaque pointer so that consumers of
 * agent_runner.h do not need sqlite3.h in their include path; only
 * experiment_log.c needs it.
 */
#ifndef AI_TRADING_EXPERIMENT_LOG_H
#define AI_TRADING_EXPERIMENT_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct experiment_log_db experiment_log_db_t; /* opaque */

typedef struct {
    char *experiment_id;
    char *agent_id;
    char *date;
    char *model_id;
    char *model_version;      /* may be NULL */
    char *prompt_version;
    char *input_snapshot_hash;
    char *request_id;          /* may be NULL */
    char *raw_response;         /* may be NULL */
    char *parsed_response;       /* may be NULL */
    char *reasoning_effort;
    long input_tokens;
    long output_tokens;
    double total_cost;
    long latency_ms;
    int retry_count;
    char *status; /* one of the values in sql/experiment_log_schema.sql's CHECK constraint */
} experiment_log_record_t;

void experiment_log_record_init(experiment_log_record_t *rec);
void experiment_log_record_free(experiment_log_record_t *rec);

/* Opens (creating if necessary) the SQLite database at db_path and ensures
 * the experiment_log table/indexes exist (idempotent, safe to call every
 * run). Returns a non-NULL handle on success, NULL on failure. */
experiment_log_db_t *experiment_log_open(const char *db_path);

/* Inserts one row. Returns 0 on success, -1 on failure. */
int experiment_log_write(experiment_log_db_t *db, const experiment_log_record_t *rec);

void experiment_log_close(experiment_log_db_t *db);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_EXPERIMENT_LOG_H */
