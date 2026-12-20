/*
 * agent_capital.h
 *
 * Decides how much cash each agent's bank account starts with.
 *
 * Two settings exist:
 *   control    CAPITAL_TABLE_PATH unset or empty. Every agent starts with
 *              AGENT_CAPITAL_DEFAULT_TWD, which is how every run before the
 *              paired design worked.
 *   per-agent  CAPITAL_TABLE_PATH names a CSV file with the header
 *              `agent_id,initial_capital_twd` (other columns are allowed
 *              and ignored). The n-th neutral, demographic and retail agent
 *              share one amount; the table is the only place that pairing
 *              is written down.
 * There is deliberately no default path: the per-agent setting is chosen
 * only by naming the file, so a run can never switch to it by accident
 * just because a file happens to exist.
 *
 * bank_server (opening accounts) and backtest_runner (the agent's own
 * "starting capital" and the end-of-run return) both call
 * agent_capital_lookup(), so the two processes cannot disagree about the
 * rule, only about the environment they were started with. The runner
 * guards against that case separately (see apps/backtest_runner.c).
 *
 * With a table in use there is no fallback to the default amount for any
 * reason: a wrong starting capital would silently corrupt a year-long run,
 * which is far worse than a run that refuses to start.
 */
#ifndef AI_TRADING_AGENT_CAPITAL_H
#define AI_TRADING_AGENT_CAPITAL_H

#include <stddef.h>
#include <stdint.h>

#include "money.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The control setting's starting capital, in whole New Taiwan dollars.
 * This is the only place the number is written; everything else derives
 * from it. */
#define AGENT_CAPITAL_DEFAULT_TWD 10000000LL
#define AGENT_CAPITAL_DEFAULT_SCALED (AGENT_CAPITAL_DEFAULT_TWD * MONEY_SCALE)

/* Environment variable that selects the per-agent setting. */
#define AGENT_CAPITAL_TABLE_ENV "CAPITAL_TABLE_PATH"

/* Largest whole-dollar amount whose scaled value still fits in int64_t. */
#define AGENT_CAPITAL_MAX_TWD (INT64_MAX / MONEY_SCALE)

typedef enum {
    AGENT_CAPITAL_OK = 0,
    /* The table is readable and well formed, but has no row for this
     * agent. Kept apart from other errors because bank_server skips such
     * ids (old ids in AGENT_ACCOUNTS) while treating every other table
     * problem as fatal. */
    AGENT_CAPITAL_NOT_IN_TABLE = 1,
    /* Anything else: unreadable file, missing column, duplicate row,
     * malformed or out-of-range amount, bad arguments, out of memory. */
    AGENT_CAPITAL_ERROR = 2
} agent_capital_status_t;

/* Value of CAPITAL_TABLE_PATH, or NULL when it is unset or empty (control
 * setting). The pointer is into the environment; do not free it. */
const char *agent_capital_table_path_from_env(void);

/* Resolves `agent_id`'s starting capital, scaled by MONEY_SCALE.
 *
 * table_path NULL or "" selects the control setting: always
 * AGENT_CAPITAL_OK with AGENT_CAPITAL_DEFAULT_SCALED (agent_id may be
 * anything non-NULL).
 *
 * Otherwise the file is parsed with the persona-table CSV reader
 * (persona_table_parse_row(), so quoting, CRLF, a BOM, ragged rows and a
 * repeated agent_id behave exactly as for the persona table). The header
 * must have agent_id and initial_capital_twd columns, whether or not the
 * agent is listed. The agent's cell must be one or more ASCII digits (the
 * reader has already removed any quoting), at least 1 and at most
 * AGENT_CAPITAL_MAX_TWD.
 *
 * On AGENT_CAPITAL_OK, *out_scaled holds the amount and *error_out (when
 * error_out is non-NULL) is set to NULL. On any other status *out_scaled
 * is set to 0 and *error_out receives a heap string saying what is wrong;
 * the caller frees it. */
agent_capital_status_t agent_capital_lookup(const char *table_path, const char *agent_id, int64_t *out_scaled,
                                            char **error_out);

/* Formats the whole-dollar part of a scaled amount with thousands
 * separators ("10,000,000"), for log lines and the end-of-run summary.
 * Returns `out`. */
char *agent_capital_format_twd(int64_t scaled, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_AGENT_CAPITAL_H */
