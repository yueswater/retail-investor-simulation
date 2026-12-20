/*
 * codex_backend.h
 *
 * Trial-run backend: gets one trading decision from the local Codex CLI
 * (`codex exec`) instead of the paid OpenAI API. Selected with
 * LLM_BACKEND=codex; see openai_client_config_from_env().
 *
 * This is NOT equivalent to the API path and its results must not be
 * reported as API results:
 *   - Codex adds its own long system prompt and tool definitions in front
 *     of ours, and loads the user's global ~/.codex/AGENTS.md.
 *   - Token counts include that overhead.
 * It exists so prompt and information-set changes can be tried without
 * spending API budget.
 *
 * Isolation requirements the implementation must meet (the agent must not
 * be able to look up prices that are in its future):
 *   - run in a fresh, empty working directory, never inside this repo;
 *   - read-only sandbox, web search disabled, optional tools disabled;
 *   - if the event stream shows the model used any tool or command, the
 *     call fails with OPENAI_STATUS_LOCAL_ERROR instead of returning a
 *     decision.
 */
#ifndef AI_TRADING_CODEX_BACKEND_H
#define AI_TRADING_CODEX_BACKEND_H

#include "openai_client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    openai_call_status_t status;  /* OPENAI_STATUS_OK only when decision_json_text holds the model's final JSON */
    int attempted;                /* 1 if the codex process was actually started (counts as one request) */
    char *decision_json_text;     /* heap; the final message, expected to match req->schema_json */
    char *raw_events;             /* heap; the `codex exec --json` event stream (JSONL), for the audit log */
    char *thread_id;              /* heap; Codex thread id, used as the request id; may be NULL */
    long input_tokens;
    long output_tokens;
    char *error_message;          /* heap; set when status != OPENAI_STATUS_OK */
} codex_result_t;

/* Runs one decision. Uses cfg->codex_model, cfg->reasoning_effort and
 * cfg->request_timeout_seconds, and req->system_prompt / user_prompt /
 * schema_json. The CODEX_BIN environment variable overrides the
 * executable name (default "codex"). Ownership of every heap field in
 * the result passes to the caller. */
codex_result_t codex_backend_run(const openai_client_config_t *cfg, const openai_request_t *req);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_CODEX_BACKEND_H */
