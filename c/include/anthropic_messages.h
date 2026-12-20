/*
 * anthropic_messages.h
 *
 * The parts of a decision call that differ when the model is Claude,
 * reached through the Anthropic Messages API
 * (https://api.anthropic.com/v1/messages) instead of the OpenAI Responses
 * API: the request body, the schema the API accepts, and the shape of the
 * reply. Everything both providers share stays in openai_client.c: DRY_RUN,
 * the budget gate, the retry loop, the HTTP transport and the parsing of
 * the decision JSON itself. openai_client.c calls these functions when
 * the configured model id starts with "claude-" (see
 * anthropic_is_claude_model).
 *
 * Request body sent for a Claude model:
 *   {
 *     "model": "<model_id>",
 *     "max_tokens": <cfg->max_output_tokens>,
 *     "system": "<system prompt>",
 *     "messages": [{"role": "user", "content": "<today's snapshot>"}],
 *     "output_config": {
 *       "effort": "<reasoning effort>",
 *       "format": {"type": "json_schema", "schema": { ...decision schema... }}
 *     }
 *   }
 * No tools, no thinking setting (the model's default adaptive thinking
 * runs) and no sampling parameters (Claude 5.5 models accept only their
 * default temperature of 1.0, the same value the OpenAI runs used).
 *
 * Reply on success (HTTP 2xx):
 *   {
 *     "id": "msg_...", "type": "message", "role": "assistant",
 *     "content": [{"type": "thinking", ...}, {"type": "text", "text": "<decision JSON>"}],
 *     "stop_reason": "end_turn" | "max_tokens" | "refusal" | ...,
 *     "usage": {"input_tokens": N, "output_tokens": N,
 *               "cache_creation_input_tokens": N, "cache_read_input_tokens": N}
 *   }
 * output_tokens already includes the thinking tokens, which are billed as
 * output.
 */
#ifndef AI_TRADING_ANTHROPIC_MESSAGES_H
#define AI_TRADING_ANTHROPIC_MESSAGES_H

#include <cjson/cJSON.h>

#include "openai_client.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ANTHROPIC_DEFAULT_BASE_URL "https://api.anthropic.com/v1/messages"
/* Sent as the anthropic-version header. 2026-10-21 rejects temperature,
 * top_p and top_k, none of which this project sends. */
#define ANTHROPIC_API_VERSION "2026-10-21"
/* Upper limit on one reply (thinking plus the decision JSON). Billing
 * follows the tokens actually produced, so a high limit costs nothing by
 * itself; the longest reply in the two OpenAI runs was 3,099 tokens. */
#define ANTHROPIC_DEFAULT_MAX_TOKENS 16000
#define ANTHROPIC_MAX_TOKENS_LIMIT 128000

/* 1 when model_id names a Claude model ("claude-" prefix), else 0. */
int anthropic_is_claude_model(const char *model_id);

/* Returns a heap copy of schema_json without the keywords the Messages
 * API's structured outputs do not accept (string length, numeric range
 * and the $schema/title annotations), at every level. Nothing else
 * changes; descriptions are kept, so the model still reads the 250-
 * character rule, and decision_validate_result() enforces it locally.
 * NULL when schema_json is not valid JSON. Caller frees. */
char *anthropic_schema_for_request(const char *schema_json);

/* Builds the JSON request body shown at the top of this file. Returns a
 * heap string (caller frees) or NULL if req->schema_json is not valid JSON. */
char *anthropic_build_request_body(const openai_client_config_t *cfg, const openai_request_t *req);

/* Reads a parsed 2xx reply into resp: request_id (the message id),
 * input_tokens (uncached plus any cache write and cache read, all
 * charged at the full input price, which can only overstate the cost),
 * output_tokens, decision_json_text (all text blocks joined, thinking
 * blocks skipped) and, on a refusal, error_message.
 * *out_is_refusal is set for stop_reason "refusal". *out_is_truncated is
 * set for "max_tokens", "model_context_window_exceeded" and any stop
 * reason this project does not expect, so an unfinished answer is never
 * taken as a decision; error_message then names the stop reason.
 * Returns 1 when root is a Messages API message, 0 otherwise. */
int anthropic_extract_envelope(const cJSON *root, openai_response_t *resp, int *out_is_refusal,
                               int *out_is_truncated);

/* 1 when an error body says the organization reached its spend limit
 * (error.details.error_code "enforced_spend_limit_reached"). Such a 429
 * carries no retry-after and retrying cannot succeed until the limit is
 * raised, so the caller does not retry it. */
int anthropic_body_is_spend_limit(const char *body);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_ANTHROPIC_MESSAGES_H */
