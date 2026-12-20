/*
 * openai_client.h
 *
 * Thin client for the OpenAI Responses API
 * (https://api.openai.com/v1/responses), specialized for this project's
 * single use case: send a system+user prompt, get back exactly one
 * decision JSON object validated against prompts/decision.schema.json via
 * Structured Outputs. When the model id starts with "claude-" the same
 * entry point calls the Anthropic Messages API instead; only the request
 * body, the auth headers and the reply shape differ (anthropic_messages.h),
 * and every guarantee below holds for both.
 *
 * Safety properties this module guarantees:
 *   - DRY_RUN=true (the default) never calls curl at all: it returns a
 *     fixed, valid, parsable HOLD decision synthesized locally.
 *   - The API key is read once from OPENAI_API_KEY, used only inside the
 *     Authorization header of the real HTTP request, and is never copied
 *     into raw_response_json, error_message, or any struct field that
 *     might get logged/printed. Callers must likewise never print
 *     cfg->api_key.
 *   - Every call consults budget_can_send() BEFORE touching the network.
 *     If the budget gate says no, OPENAI_STATUS_BUDGET_EXCEEDED is
 *     returned immediately with zero network activity and zero cost.
 *   - A failed call (network error, timeout, non-2xx, refusal, truncated
 *     output, JSON parse failure) is NEVER reported as a HOLD decision.
 *     openai_response_t.decision_parsed is only ever 1 when status is
 *     OPENAI_STATUS_OK or OPENAI_STATUS_DRY_RUN.
 *
 * Implementation depends on libcurl and cJSON (both required by the root
 * CMakeLists.txt via find_package(CURL) / the cjson find_path/find_library
 * check), so openai_client.c cannot be compiled on a machine missing
 * libcurl-dev / libcjson-dev headers -- see tests/test_openai_client.c
 * for what should be verified once those are installed.
 */
#ifndef AI_TRADING_OPENAI_CLIENT_H
#define AI_TRADING_OPENAI_CLIENT_H

#include "budget.h"
#include "decision_validate.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- configuration -------------------------------------------------------- */

typedef struct {
    char *api_key;      /* from OPENAI_API_KEY; NULL if unset. NEVER log/print this. */
    char *base_url;       /* from OPENAI_BASE_URL, default "https://api.openai.com/v1/responses" */
    char *model_id;        /* from OPENAI_MODEL, default "gpt-6.1-terra" */
    char *reasoning_effort; /* from OPENAI_REASONING_EFFORT, default "low" (the project spec's value) */
    int structured_outputs;  /* fixed 1 (true) per project spec */
    int request_timeout_seconds; /* from REQUEST_TIMEOUT_SECONDS, default 120 */
    int max_retries;              /* from OPENAI_MAX_RETRIES, default 6, clamped to 0..OPENAI_MAX_RETRIES_LIMIT;
                                     retries after a 429 / 5xx / connection error, with a wait before each
                                     (see openai_retry_delay_ms) */
    int dry_run;                    /* from DRY_RUN; defaults to 1 (true) -- see .c for exact parsing rule */
    int use_codex_backend;            /* 1 when LLM_BACKEND=codex: decide through the local Codex CLI, not the API */
    char *codex_model;                 /* model name passed to `codex exec -m`; model_id is then "codex-cli:<this>" */
    int use_anthropic;                   /* 1 when model_id starts with "claude-": call the Anthropic Messages
                                            API (see anthropic_messages.h) instead of the OpenAI Responses API */
    int max_output_tokens;                /* Claude only: max_tokens of one reply, from ANTHROPIC_MAX_TOKENS,
                                             default ANTHROPIC_DEFAULT_MAX_TOKENS (16000) */
} openai_client_config_t;

/* Reads OPENAI_MODEL, OPENAI_REASONING_EFFORT, DRY_RUN,
 * REQUEST_TIMEOUT_SECONDS and OPENAI_MAX_RETRIES from the environment.
 * The model decides the provider: a model id starting with "claude-"
 * takes its key from ANTHROPIC_API_KEY and its URL from
 * ANTHROPIC_BASE_URL (default https://api.anthropic.com/v1/messages);
 * any other model uses OPENAI_API_KEY and OPENAI_BASE_URL. The other
 * provider's key is never read, so it can never be sent to the wrong
 * host. DRY_RUN defaults to true (safe) whenever unset or unparseable --
 * a real network call only happens when DRY_RUN is explicitly
 * "false"/"0" AND the provider's API key is non-empty. */
openai_client_config_t openai_client_config_from_env(void);
void openai_client_config_free(openai_client_config_t *cfg);

/* ---- request -------------------------------------------------------------- */

typedef struct {
    char *system_prompt;         /* contents of prompts/neutral.md or prompts/retail.md */
    char *user_prompt;             /* today's market snapshot, built by agent_runner */
    char *prompt_version;           /* e.g. "neutral-v1" */
    char *input_snapshot_hash;       /* FNV-1a hex of system_prompt+user_prompt, from hashutil.h */
    char *schema_json;                /* contents of prompts/decision.schema.json */
    char *schema_name;                 /* structured-output schema name, e.g. "trading_decision" */
} openai_request_t;

/* ---- response -------------------------------------------------------------- */

typedef enum {
    OPENAI_STATUS_OK = 0,
    OPENAI_STATUS_DRY_RUN,
    OPENAI_STATUS_API_ERROR,
    OPENAI_STATUS_TIMEOUT,
    OPENAI_STATUS_JSON_PARSE_ERROR,
    OPENAI_STATUS_SCHEMA_INVALID,
    OPENAI_STATUS_REFUSAL,
    OPENAI_STATUS_TRUNCATED,
    OPENAI_STATUS_BUDGET_EXCEEDED,
    OPENAI_STATUS_MISSING_API_KEY,
    OPENAI_STATUS_LOCAL_ERROR
} openai_call_status_t;

const char *openai_status_to_string(openai_call_status_t status);

typedef struct {
    openai_call_status_t status;
    char *request_id;             /* heap, provider request id; NULL if never obtained */
    char *raw_response_json;        /* heap, full raw HTTP response body (or error body) */
    char *decision_json_text;        /* heap, the model's structured-output JSON text; NULL if never obtained */
    decision_result_t decision;       /* populated only when decision_parsed == 1 */
    int decision_parsed;                /* 1 iff decision holds a successfully-parsed result */
    long input_tokens;
    long output_tokens;
    double cost_usd;
    int retry_count;
    long latency_ms;
    char *error_message; /* heap, human-readable, never contains the API key */
} openai_response_t;

void openai_response_free(openai_response_t *resp);

/* Reads a UTF-8 text file (e.g. prompts/decision.schema.json or
 * prompts/neutral.md) fully into a heap-allocated, NUL-terminated buffer.
 * Returns NULL on any I/O error. */
char *openai_read_text_file(const char *path);

/* Builds the JSON body sent to the Responses API: the model id, exactly
 * two input messages (system, user), the reasoning effort and the
 * structured-output schema. Nothing else, and in particular no tools.
 * Exposed so a test can pin that shape. Returns a heap string (caller
 * frees) or NULL if req->schema_json is not valid JSON. */
char *openai_client_build_request_body(const openai_client_config_t *cfg, const openai_request_t *req);

/* The single entry point: send one decision request. Internally:
 *   1. If DRY_RUN: synthesize a fixed HOLD decision, no network call, no
 *      budget consumption, status = OPENAI_STATUS_DRY_RUN.
 *   2. Else: check budget_can_send(budget_cfg, budget_state); if denied,
 *      return status = OPENAI_STATUS_BUDGET_EXCEEDED immediately.
 *   3. Else: require a non-empty API key; otherwise
 *      OPENAI_STATUS_MISSING_API_KEY.
 *   4. Else: POST to cfg->base_url via libcurl, with retry (up to
 *      cfg->max_retries) on transient failures (timeout / connection
 *      error / 429 / 5xx), incrementing retry_count each retry and waiting
 *      before each one (see "retry and backoff" below). A 429 whose body
 *      says "insufficient_quota" is not retried: the account is out of
 *      credit and waiting cannot help.
 *   5. On HTTP success, parse usage -> budget_record_usage(); parse the
 *      structured-output text -> decision_result_t; detect refusal /
 *      truncation from the response envelope.
 *
 * budget_state is mutated in place (request_count, total_cost_usd,
 * in_flight bookkeeping); budget_cfg is read-only.
 */
openai_response_t openai_client_send(const openai_client_config_t *cfg,
                                      const openai_request_t *req,
                                      const budget_config_t *budget_cfg,
                                      budget_state_t *budget_state);

/* ---- retry and backoff ------------------------------------------------------
 *
 * Before retry n (n = 1 for the first retry) openai_client_send() waits:
 *   - the server's instruction when the failed response carried one:
 *     `retry-after-ms` (OpenAI; milliseconds) if present and valid, else
 *     `Retry-After` (delta-seconds, or an HTTP-date). Honoured up to
 *     OPENAI_RETRY_SERVER_HINT_CAP_MS;
 *   - otherwise exponential backoff with jitter: nominal
 *     d = min(OPENAI_RETRY_BASE_MS * 2^(n-1), OPENAI_RETRY_BACKOFF_CAP_MS),
 *     actual wait uniformly in [d/2, d).
 * The waits of one call add up to at most OPENAI_RETRY_MAX_TOTAL_WAIT_MS;
 * the last wait is shortened to fit, and once that budget is spent the
 * call fails with its last error instead of retrying. Each attempt itself
 * is bounded by REQUEST_TIMEOUT_SECONDS. One line per wait goes to stderr.
 */
#define OPENAI_DEFAULT_MAX_RETRIES 6
#define OPENAI_MAX_RETRIES_LIMIT 10
#define OPENAI_RETRY_BASE_MS 1000L
#define OPENAI_RETRY_BACKOFF_CAP_MS 60000L
#define OPENAI_RETRY_SERVER_HINT_CAP_MS 120000L
#define OPENAI_RETRY_MAX_TOTAL_WAIT_MS 300000L

/* Pure: milliseconds to wait before retry number `attempt` (1-based).
 * server_hint_ms < 0 means "no server instruction"; otherwise it is
 * honoured, capped at OPENAI_RETRY_SERVER_HINT_CAP_MS. jitter01 is a
 * caller-supplied random value in [0, 1) (values outside are clamped).
 * attempt < 1 is treated as 1. */
long openai_retry_delay_ms(int attempt, long server_hint_ms, double jitter01);

/* Pure: parses a `Retry-After` header value. Delta-seconds ("30",
 * fractions accepted) or an HTTP-date (relative to `now`; a date in the
 * past means 0). Returns milliseconds, or -1 when the value is empty,
 * negative, not a number or not a date. Not capped here. */
long openai_parse_retry_after(const char *value, long long now_epoch_seconds);

/* Pure: parses OpenAI's `retry-after-ms` header value (a non-negative
 * number of milliseconds). Returns it rounded up, or -1 when invalid. */
long openai_parse_retry_after_ms(const char *value);

/* Every wait goes through this function pointer. NULL restores the real
 * sleep. For tests only, so that they never sleep; not thread-safe. */
typedef void (*openai_sleep_fn_t)(long ms);
void openai_client_set_sleep_fn(openai_sleep_fn_t fn);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_OPENAI_CLIENT_H */
