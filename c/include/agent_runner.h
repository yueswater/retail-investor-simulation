/*
 * agent_runner.h
 *
 * Orchestrates one decision cycle for one agent persona:
 *   1. build the system prompt: prompts/system.md, preceded by the
 *      profile's persona block (none for neutral, prompts/retail.md for
 *      retail, prompts/demographic.md rendered with the agent's row of the
 *      persona table for demographic; see persona.h)
 *   2. build the user prompt from today's market snapshot
 *   3. call openai_client_send() (DRY_RUN or real, budget-gated)
 *   4. re-validate the parsed decision via decision_validate_result()
 *      (schema-level validation: action/shares/reason -- NOT bank rules)
 *   5. write one row to the experiment log, whatever the outcome
 *   6. on success with a genuine trade decision, build a
 *      pending_order_list_t and optionally hand it to a bank_submit_fn_t
 *      callback (this module never talks to the bank process itself)
 *
 * Hard invariant: has_executable_decision is 1 ONLY when the call
 * genuinely succeeded (status OK or DRY_RUN), the decision passed schema
 * validation, AND there is at least one order. Any failure anywhere in
 * the pipeline (API error, timeout, refusal, truncation, JSON parse
 * error, schema violation, budget block, local I/O error) always yields
 * has_executable_decision == 0 and an empty pending_orders list --
 * failures are never silently turned into a HOLD order.
 */
#ifndef AI_TRADING_AGENT_RUNNER_H
#define AI_TRADING_AGENT_RUNNER_H

#include "budget.h"
#include "decision_validate.h"
#include "experiment_log.h"
#include "openai_client.h"
#include "pending_order.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Minimal representation of "today's market context" needed to build the
 * user prompt. The actual market-data loading/formatting pipeline (reading
 * parquet files, computing indicators, etc.) is owned elsewhere in the
 * project; agent_runner only needs the final human-readable text plus the
 * date, which is why this struct is deliberately thin. */
typedef struct {
    char *date;                  /* ISO-8601, e.g. "2026-11-27" */
    char *market_context_text;    /* pre-rendered text describing prices/portfolio/etc. */
} market_snapshot_t;

void market_snapshot_init(market_snapshot_t *snapshot, const char *date,
                           const char *market_context_text);
void market_snapshot_free(market_snapshot_t *snapshot);

typedef struct {
    openai_client_config_t openai_cfg;
    budget_config_t budget_cfg;
    char *agent_id;             /* e.g. "neutral-agent-1" */
    char *prompt_profile;         /* "neutral", "retail" or "demographic" */
    char *prompts_dir;              /* default "prompts" */
    char *schema_path;                /* default "prompts/decision.schema.json" */
    char *persona_table_path;          /* env PERSONA_TABLE_PATH, default "config/agent_personas.csv";
                                        * read only by the demographic profile */
    char *experiment_db_path;          /* default "./data/experiment_log.sqlite"; NULL disables logging */
} agent_runner_config_t;

/* Builds a config from environment variables plus the given agent_id and
 * prompt_profile ("neutral", "retail" or "demographic"; not validated
 * here -- agent_runner_build_system_prompt() rejects anything else).
 * Environment: PROMPTS_DIR, PERSONA_TABLE_PATH, EXPERIMENT_LOG_DB_PATH,
 * plus the OpenAI client and budget variables. Returns a config with all
 * strings heap-allocated; free with agent_runner_config_free(). */
agent_runner_config_t agent_runner_config_from_env(const char *agent_id,
                                                     const char *prompt_profile);
void agent_runner_config_free(agent_runner_config_t *cfg);

typedef struct {
    openai_call_status_t status;
    pending_order_list_t pending_orders;
    int has_executable_decision; /* see invariant above */
    char *hold_reason;             /* non-NULL only for a genuine, valid HOLD */
    char *error_message;            /* non-NULL on any non-OK/DRY_RUN outcome */
    experiment_log_record_t log_record; /* always fully populated for audit, regardless of outcome */
} agent_run_result_t;

void agent_run_result_free(agent_run_result_t *result);

/* Builds the exact system prompt this agent sends, via
 * persona_build_system_prompt() (see persona.h for the rules). Returns a
 * heap string, or NULL with the reason in *error_out (heap, caller frees;
 * error_out may be NULL). Callers that run many days should call this once
 * at startup to fail fast on a misconfiguration. */
char *agent_runner_build_system_prompt(const agent_runner_config_t *cfg, char **error_out);

/* Pure text templating, no I/O: turns a market_snapshot_t into the user
 * prompt body. Deterministic and side-effect free. */
char *agent_runner_build_user_prompt(const market_snapshot_t *snapshot);

/* Runs exactly one decision cycle. `budget_state` is mutated in place
 * (shared across calls within a run so budget limits apply cumulatively).
 * `submit_cb`/`submit_user_data` are optional (NULL is fine) and are only
 * invoked when has_executable_decision is 1 -- agent_runner itself never
 * talks to the bank process. */
agent_run_result_t agent_runner_run_once(const agent_runner_config_t *cfg,
                                          budget_state_t *budget_state,
                                          const market_snapshot_t *snapshot,
                                          bank_submit_fn_t submit_cb, void *submit_user_data);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_AGENT_RUNNER_H */
