/*
 * agent_runner.c
 *
 * See agent_runner.h for the full contract. This file depends on
 * openai_client.h (libcurl + cJSON) and experiment_log.h (libsqlite3)
 * transitively, so like those modules it requires the corresponding -dev
 * packages to compile.
 */
#include "agent_runner.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hashutil.h"
#include "persona.h"

/* ---- small helpers --------------------------------------------------------- */

static char *xstrdup(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, s, len + 1);
    return copy;
}

static char *xstrdup_or_empty(const char *s) { return xstrdup(s != NULL ? s : ""); }

static char *env_or_default(const char *name, const char *default_value) {
    const char *v = getenv(name);
    return xstrdup_or_empty((v != NULL && v[0] != '\0') ? v : default_value);
}

/* Heap-allocated sprintf-style concat; caller frees. Returns NULL on
 * allocation failure. */
static char *join_path(const char *dir, const char *filename) {
    size_t dir_len = strlen(dir);
    int needs_slash = (dir_len > 0 && dir[dir_len - 1] != '/');
    size_t total = dir_len + (needs_slash ? 1 : 0) + strlen(filename) + 1;
    char *out = (char *)malloc(total);
    if (out == NULL) {
        return NULL;
    }
    snprintf(out, total, "%s%s%s", dir, needs_slash ? "/" : "", filename);
    return out;
}

/* ---- market_snapshot_t ------------------------------------------------------ */

void market_snapshot_init(market_snapshot_t *snapshot, const char *date,
                           const char *market_context_text) {
    snapshot->date = xstrdup_or_empty(date);
    snapshot->market_context_text = xstrdup_or_empty(market_context_text);
}

void market_snapshot_free(market_snapshot_t *snapshot) {
    if (snapshot == NULL) {
        return;
    }
    free(snapshot->date);
    free(snapshot->market_context_text);
    snapshot->date = NULL;
    snapshot->market_context_text = NULL;
}

/* ---- config ------------------------------------------------------------------ */

agent_runner_config_t agent_runner_config_from_env(const char *agent_id,
                                                     const char *prompt_profile) {
    agent_runner_config_t cfg;
    cfg.openai_cfg = openai_client_config_from_env();
    cfg.budget_cfg = budget_config_from_env();
    cfg.agent_id = xstrdup_or_empty(agent_id != NULL ? agent_id : "agent-unnamed");
    cfg.prompt_profile = xstrdup_or_empty(prompt_profile != NULL ? prompt_profile : "neutral");
    cfg.prompts_dir = env_or_default("PROMPTS_DIR", "prompts");
    cfg.schema_path = join_path(cfg.prompts_dir, "decision.schema.json");
    /* Only the demographic profile reads the table, but the path is always
     * resolved so every profile's config looks the same. */
    cfg.persona_table_path = env_or_default("PERSONA_TABLE_PATH", PERSONA_TABLE_DEFAULT_PATH);

    const char *db_path_env = getenv("EXPERIMENT_LOG_DB_PATH");
    if (db_path_env != NULL && db_path_env[0] != '\0') {
        cfg.experiment_db_path = xstrdup(db_path_env);
    } else {
        cfg.experiment_db_path = xstrdup("./data/experiment_log.sqlite");
    }

    return cfg;
}

void agent_runner_config_free(agent_runner_config_t *cfg) {
    if (cfg == NULL) {
        return;
    }
    openai_client_config_free(&cfg->openai_cfg);
    free(cfg->agent_id);
    free(cfg->prompt_profile);
    free(cfg->prompts_dir);
    free(cfg->schema_path);
    free(cfg->persona_table_path);
    free(cfg->experiment_db_path);
    cfg->agent_id = NULL;
    cfg->prompt_profile = NULL;
    cfg->prompts_dir = NULL;
    cfg->schema_path = NULL;
    cfg->persona_table_path = NULL;
    cfg->experiment_db_path = NULL;
}

/* ---- prompt loading / templating --------------------------------------------- */

char *agent_runner_build_system_prompt(const agent_runner_config_t *cfg, char **error_out) {
    /* All composition rules live in persona.c, so the backtest's startup
     * check and every daily decision build the prompt the same way. */
    return persona_build_system_prompt(cfg->prompts_dir, cfg->prompt_profile, cfg->persona_table_path,
                                       cfg->agent_id, error_out);
}

char *agent_runner_build_user_prompt(const market_snapshot_t *snapshot) {
    const char *date = snapshot->date != NULL ? snapshot->date : "";
    const char *context = snapshot->market_context_text != NULL ? snapshot->market_context_text : "";

    static const char *const TEMPLATE =
        "# Trading date: %s\n\n"
        "## Market snapshot and portfolio context\n\n"
        "%s\n\n"
        "Respond now with exactly one JSON object matching the required "
        "schema: either one or more orders in `orders`, or an empty "
        "`orders` array with a `hold_reason` explaining why you are "
        "holding.\n";

    size_t needed = strlen(TEMPLATE) + strlen(date) + strlen(context) + 1;
    char *out = (char *)malloc(needed);
    if (out == NULL) {
        return NULL;
    }
    snprintf(out, needed, TEMPLATE, date, context);
    return out;
}

/* ---- result lifecycle ---------------------------------------------------------- */

static void agent_run_result_init(agent_run_result_t *result) {
    result->status = OPENAI_STATUS_LOCAL_ERROR;
    pending_order_list_init(&result->pending_orders);
    result->has_executable_decision = 0;
    result->hold_reason = NULL;
    result->error_message = NULL;
    experiment_log_record_init(&result->log_record);
}

void agent_run_result_free(agent_run_result_t *result) {
    if (result == NULL) {
        return;
    }
    pending_order_list_free(&result->pending_orders);
    free(result->hold_reason);
    free(result->error_message);
    experiment_log_record_free(&result->log_record);
    result->hold_reason = NULL;
    result->error_message = NULL;
}

/* ---- the one entry point -------------------------------------------------------- */

static char *make_experiment_id(const char *agent_id, const char *date, const char *hash_hex) {
    /* Not a cryptographic/collision-proof id -- just a readable, stable
     * label unique enough for research bookkeeping within one run. */
    size_t needed = strlen(agent_id) + strlen(date) + strlen(hash_hex) + 3;
    char *out = (char *)malloc(needed);
    if (out == NULL) {
        return NULL;
    }
    snprintf(out, needed, "%s-%s-%s", agent_id, date, hash_hex);
    return out;
}

/* Fills result->log_record from everything we know so far. Called exactly
 * once at the end of agent_runner_run_once(), regardless of outcome. */
static void populate_log_record(experiment_log_record_t *log, const agent_runner_config_t *cfg,
                                 const market_snapshot_t *snapshot, const char *prompt_version,
                                 const char *input_snapshot_hash, const openai_response_t *resp) {
    log->experiment_id = make_experiment_id(cfg->agent_id, snapshot->date, input_snapshot_hash);
    log->agent_id = xstrdup_or_empty(cfg->agent_id);
    log->date = xstrdup_or_empty(snapshot->date);
    log->model_id = xstrdup_or_empty(cfg->openai_cfg.model_id);
    log->model_version = NULL; /* Responses API does not currently echo back a
                                 * separate model_version distinct from model_id;
                                 * left NULL rather than guessed. */
    log->prompt_version = xstrdup_or_empty(prompt_version);
    log->input_snapshot_hash = xstrdup_or_empty(input_snapshot_hash);
    log->reasoning_effort = xstrdup_or_empty(cfg->openai_cfg.reasoning_effort);

    if (resp != NULL) {
        log->request_id = resp->request_id != NULL ? xstrdup(resp->request_id) : NULL;
        log->raw_response = resp->raw_response_json != NULL ? xstrdup(resp->raw_response_json) : NULL;
        log->parsed_response =
            resp->decision_json_text != NULL ? xstrdup(resp->decision_json_text) : NULL;
        log->input_tokens = resp->input_tokens;
        log->output_tokens = resp->output_tokens;
        log->total_cost = resp->cost_usd;
        log->latency_ms = resp->latency_ms;
        log->retry_count = resp->retry_count;
        log->status = xstrdup(openai_status_to_string(resp->status));
    } else {
        log->status = xstrdup(openai_status_to_string(OPENAI_STATUS_LOCAL_ERROR));
    }
}

agent_run_result_t agent_runner_run_once(const agent_runner_config_t *cfg,
                                          budget_state_t *budget_state,
                                          const market_snapshot_t *snapshot,
                                          bank_submit_fn_t submit_cb, void *submit_user_data) {
    agent_run_result_t result;
    agent_run_result_init(&result);

    char prompt_version[80];
    /* v3: shared instructions moved to prompts/system.md, with the persona
     * block (none, retail or demographic) placed in front of them. */
    snprintf(prompt_version, sizeof(prompt_version), "%s-v6", cfg->prompt_profile);

    char *system_prompt_error = NULL;
    char *system_prompt = agent_runner_build_system_prompt(cfg, &system_prompt_error);
    char *user_prompt = agent_runner_build_user_prompt(snapshot);
    char *schema_json = system_prompt != NULL ? openai_read_text_file(cfg->schema_path) : NULL;

    if (system_prompt == NULL || user_prompt == NULL || schema_json == NULL) {
        result.status = OPENAI_STATUS_LOCAL_ERROR;
        /* Report the first thing that actually went wrong, so a log line
         * says e.g. which agent is missing from the persona table. */
        if (system_prompt == NULL) {
            result.error_message = system_prompt_error != NULL
                                       ? system_prompt_error
                                       : xstrdup("failed to build system prompt (out of memory)");
            system_prompt_error = NULL;
        } else if (user_prompt == NULL) {
            result.error_message = xstrdup("failed to build user prompt (out of memory)");
        } else {
            size_t needed = strlen(cfg->schema_path) + 64;
            result.error_message = (char *)malloc(needed);
            if (result.error_message != NULL) {
                snprintf(result.error_message, needed, "cannot read decision schema file \"%s\"",
                         cfg->schema_path);
            }
        }
        free(system_prompt_error);

        char combined[256] = "";
        snprintf(combined, sizeof(combined), "%s||%s",
                  system_prompt != NULL ? system_prompt : "", user_prompt != NULL ? user_prompt : "");
        char hash_hex[17];
        fnv1a64_hex(combined, hash_hex, sizeof(hash_hex));
        populate_log_record(&result.log_record, cfg, snapshot, prompt_version, hash_hex, NULL);

        free(system_prompt);
        free(user_prompt);
        free(schema_json);
        return result;
    }

    size_t combined_len = strlen(system_prompt) + strlen(user_prompt) + 3;
    char *combined = (char *)malloc(combined_len);
    char hash_hex[17];
    if (combined != NULL) {
        snprintf(combined, combined_len, "%s||%s", system_prompt, user_prompt);
        fnv1a64_hex(combined, hash_hex, sizeof(hash_hex));
        free(combined);
    } else {
        fnv1a64_hex("", hash_hex, sizeof(hash_hex));
    }

    openai_request_t req;
    req.system_prompt = system_prompt;
    req.user_prompt = user_prompt;
    req.prompt_version = prompt_version;
    req.input_snapshot_hash = hash_hex;
    req.schema_json = schema_json;
    req.schema_name = "trading_decision";

    openai_response_t resp =
        openai_client_send(&cfg->openai_cfg, &req, &cfg->budget_cfg, budget_state);

    populate_log_record(&result.log_record, cfg, snapshot, prompt_version, hash_hex, &resp);

    if (resp.status != OPENAI_STATUS_OK && resp.status != OPENAI_STATUS_DRY_RUN) {
        /* CRITICAL INVARIANT: any non-OK/DRY_RUN status must never produce
         * an executable decision. This is exactly the "API failure must
         * not silently become a HOLD" rule from the project spec. */
        result.status = resp.status;
        result.error_message =
            xstrdup(resp.error_message != NULL ? resp.error_message
                                                 : "call did not succeed and produced no decision");
        result.has_executable_decision = 0;
        pending_order_list_init(&result.pending_orders);
    } else {
        size_t bad_index = 0;
        decision_validation_error_t verr = decision_validate_result(&resp.decision, &bad_index);
        if (verr != DECISION_VALID_OK) {
            result.status = OPENAI_STATUS_SCHEMA_INVALID;
            char msg[256];
            snprintf(msg, sizeof(msg), "decision failed schema validation at order %zu: %s",
                      bad_index, decision_validation_error_string(verr));
            result.error_message = xstrdup(msg);
            result.has_executable_decision = 0;
            pending_order_list_init(&result.pending_orders);
            free(result.log_record.status);
            result.log_record.status = xstrdup(openai_status_to_string(OPENAI_STATUS_SCHEMA_INVALID));
        } else {
            result.status = resp.status; /* OK or DRY_RUN */
            if (pending_order_list_from_decision(&result.pending_orders, &resp.decision) != 0) {
                result.status = OPENAI_STATUS_LOCAL_ERROR;
                result.error_message = xstrdup("out of memory building pending order list");
                result.has_executable_decision = 0;
            } else {
                result.has_executable_decision = (result.pending_orders.count > 0);
                if (!result.has_executable_decision) {
                    result.hold_reason =
                        xstrdup_or_empty(resp.decision.hold_reason != NULL ? resp.decision.hold_reason
                                                                             : "");
                }
                if (result.has_executable_decision && submit_cb != NULL) {
                    submit_cb(&result.pending_orders, submit_user_data);
                }
            }
        }
    }

    if (cfg->experiment_db_path != NULL) {
        experiment_log_db_t *db = experiment_log_open(cfg->experiment_db_path);
        if (db != NULL) {
            /* Best-effort: a logging failure must not crash the decision
             * pipeline, but it also must not be silently invisible --
             * surface it on stderr since there is no separate app-level
             * logger in this module. */
            if (experiment_log_write(db, &result.log_record) != 0) {
                fprintf(stderr, "agent_runner: WARNING failed to write experiment_log row\n");
            }
            experiment_log_close(db);
        } else {
            fprintf(stderr, "agent_runner: WARNING could not open experiment log db at %s\n",
                     cfg->experiment_db_path);
        }
    }

    free(system_prompt);
    free(user_prompt);
    free(schema_json);
    openai_response_free(&resp);

    return result;
}
