/*
 * anthropic_messages.c
 *
 * See anthropic_messages.h for the request and reply shapes. Pure
 * functions only: no network, no environment, no budget. openai_client.c
 * owns the HTTP call, the retries and the cost accounting for both
 * providers.
 */
#include "anthropic_messages.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *dup_string(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (copy != NULL) {
        memcpy(copy, s, len + 1);
    }
    return copy;
}

int anthropic_is_claude_model(const char *model_id) {
    return model_id != NULL && strncmp(model_id, "claude-", strlen("claude-")) == 0;
}

/* ---- schema ------------------------------------------------------------------ */

/* Schema keywords the Messages API's structured outputs reject. Only
 * keywords are removed: a property that happens to be named "title" sits
 * under "properties" and is never touched (see strip_schema). */
static const char *const UNSUPPORTED_KEYWORDS[] = {
    "minLength", "maxLength", "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum",
    "multipleOf", "$schema", "title",
};

/* Keywords whose value is a map from names to subschemas. */
static int is_schema_map_keyword(const char *key) {
    return strcmp(key, "properties") == 0 || strcmp(key, "$defs") == 0 || strcmp(key, "definitions") == 0 ||
           strcmp(key, "patternProperties") == 0;
}

/* Keywords whose value is one subschema. */
static int is_single_schema_keyword(const char *key) {
    return strcmp(key, "items") == 0 || strcmp(key, "additionalProperties") == 0 || strcmp(key, "not") == 0 ||
           strcmp(key, "if") == 0 || strcmp(key, "then") == 0 || strcmp(key, "else") == 0 ||
           strcmp(key, "contains") == 0;
}

/* Keywords whose value is an array of subschemas. */
static int is_schema_list_keyword(const char *key) {
    return strcmp(key, "anyOf") == 0 || strcmp(key, "allOf") == 0 || strcmp(key, "oneOf") == 0 ||
           strcmp(key, "prefixItems") == 0;
}

static void strip_schema(cJSON *schema) {
    if (!cJSON_IsObject(schema)) {
        return; /* e.g. "additionalProperties": false */
    }
    for (size_t i = 0; i < sizeof(UNSUPPORTED_KEYWORDS) / sizeof(UNSUPPORTED_KEYWORDS[0]); i++) {
        cJSON_DeleteItemFromObjectCaseSensitive(schema, UNSUPPORTED_KEYWORDS[i]);
    }
    cJSON *child = NULL;
    cJSON_ArrayForEach(child, schema) {
        if (child->string == NULL) {
            continue;
        }
        if (is_schema_map_keyword(child->string) && cJSON_IsObject(child)) {
            cJSON *sub = NULL;
            cJSON_ArrayForEach(sub, child) {
                strip_schema(sub);
            }
        } else if (is_single_schema_keyword(child->string)) {
            strip_schema(child);
        } else if (is_schema_list_keyword(child->string) && cJSON_IsArray(child)) {
            cJSON *sub = NULL;
            cJSON_ArrayForEach(sub, child) {
                strip_schema(sub);
            }
        }
    }
}

char *anthropic_schema_for_request(const char *schema_json) {
    if (schema_json == NULL) {
        return NULL;
    }
    cJSON *schema = cJSON_Parse(schema_json);
    if (schema == NULL) {
        return NULL;
    }
    strip_schema(schema);
    char *out = cJSON_PrintUnformatted(schema);
    cJSON_Delete(schema);
    return out;
}

/* ---- request ----------------------------------------------------------------- */

char *anthropic_build_request_body(const openai_client_config_t *cfg, const openai_request_t *req) {
    cJSON *schema = cJSON_Parse(req->schema_json != NULL ? req->schema_json : "");
    if (schema == NULL) {
        return NULL;
    }
    strip_schema(schema);

    int max_tokens = cfg->max_output_tokens > 0 ? cfg->max_output_tokens : ANTHROPIC_DEFAULT_MAX_TOKENS;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", cfg->model_id != NULL ? cfg->model_id : "");
    cJSON_AddNumberToObject(root, "max_tokens", (double)max_tokens);
    cJSON_AddStringToObject(root, "system", req->system_prompt != NULL ? req->system_prompt : "");

    cJSON *messages = cJSON_CreateArray();
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "role", "user");
    cJSON_AddStringToObject(user, "content", req->user_prompt != NULL ? req->user_prompt : "");
    cJSON_AddItemToArray(messages, user);
    cJSON_AddItemToObject(root, "messages", messages);

    cJSON *output_config = cJSON_CreateObject();
    if (cfg->reasoning_effort != NULL && cfg->reasoning_effort[0] != '\0') {
        cJSON_AddStringToObject(output_config, "effort", cfg->reasoning_effort);
    }
    cJSON *format = cJSON_CreateObject();
    cJSON_AddStringToObject(format, "type", "json_schema");
    cJSON_AddItemToObject(format, "schema", schema); /* ownership moves to format */
    cJSON_AddItemToObject(output_config, "format", format);
    cJSON_AddItemToObject(root, "output_config", output_config);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* ---- reply ------------------------------------------------------------------- */

static long usage_number(const cJSON *usage, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(usage, key);
    return cJSON_IsNumber(v) && v->valuedouble > 0 ? (long)v->valuedouble : 0L;
}

/* Appends text to *acc (a heap string or NULL). Returns 0 on success. */
static int append_text(char **acc, const char *text) {
    size_t old_len = *acc != NULL ? strlen(*acc) : 0;
    size_t add_len = strlen(text);
    char *grown = (char *)realloc(*acc, old_len + add_len + 1);
    if (grown == NULL) {
        return -1;
    }
    memcpy(grown + old_len, text, add_len + 1);
    *acc = grown;
    return 0;
}

int anthropic_extract_envelope(const cJSON *root, openai_response_t *resp, int *out_is_refusal,
                               int *out_is_truncated) {
    *out_is_refusal = 0;
    *out_is_truncated = 0;

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "message") != 0 || !cJSON_IsArray(content)) {
        return 0;
    }

    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsString(id)) {
        free(resp->request_id);
        resp->request_id = dup_string(id->valuestring);
    }

    /* Read usage before anything else: every outcome below was billed. */
    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    if (cJSON_IsObject(usage)) {
        resp->input_tokens = usage_number(usage, "input_tokens") +
                             usage_number(usage, "cache_creation_input_tokens") +
                             usage_number(usage, "cache_read_input_tokens");
        resp->output_tokens = usage_number(usage, "output_tokens");
    }

    char *text = NULL;
    const cJSON *block = NULL;
    cJSON_ArrayForEach(block, content) {
        const cJSON *block_type = cJSON_GetObjectItemCaseSensitive(block, "type");
        const cJSON *block_text = cJSON_GetObjectItemCaseSensitive(block, "text");
        if (cJSON_IsString(block_type) && strcmp(block_type->valuestring, "text") == 0 &&
            cJSON_IsString(block_text)) {
            if (append_text(&text, block_text->valuestring) != 0) {
                free(text);
                text = NULL;
                break;
            }
        }
    }
    free(resp->decision_json_text);
    resp->decision_json_text = text;

    const cJSON *stop = cJSON_GetObjectItemCaseSensitive(root, "stop_reason");
    const char *stop_reason = cJSON_IsString(stop) ? stop->valuestring : "";
    if (strcmp(stop_reason, "end_turn") == 0 || strcmp(stop_reason, "stop_sequence") == 0) {
        return 1;
    }

    char msg[256];
    if (strcmp(stop_reason, "refusal") == 0) {
        *out_is_refusal = 1;
        const cJSON *details = cJSON_GetObjectItemCaseSensitive(root, "stop_details");
        const cJSON *explanation = cJSON_GetObjectItemCaseSensitive(details, "explanation");
        const cJSON *category = cJSON_GetObjectItemCaseSensitive(details, "category");
        if (cJSON_IsString(explanation) && explanation->valuestring[0] != '\0') {
            snprintf(msg, sizeof(msg), "model refused (stop_reason refusal): %s", explanation->valuestring);
        } else {
            snprintf(msg, sizeof(msg), "model refused (stop_reason refusal, category %s)",
                     cJSON_IsString(category) ? category->valuestring : "none");
        }
    } else {
        *out_is_truncated = 1;
        if (strcmp(stop_reason, "max_tokens") == 0) {
            snprintf(msg, sizeof(msg),
                     "model output was truncated before completion (stop_reason max_tokens; "
                     "raise ANTHROPIC_MAX_TOKENS)");
        } else {
            snprintf(msg, sizeof(msg), "model stopped before a normal end (stop_reason '%.80s')",
                     stop_reason[0] != '\0' ? stop_reason : "(missing)");
        }
    }
    free(resp->error_message);
    resp->error_message = dup_string(msg);
    return 1;
}

int anthropic_body_is_spend_limit(const char *body) {
    if (body == NULL) {
        return 0;
    }
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return 0;
    }
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    const cJSON *details = cJSON_GetObjectItemCaseSensitive(error, "details");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(details, "error_code");
    int limited = cJSON_IsString(code) && strcmp(code->valuestring, "enforced_spend_limit_reached") == 0;
    cJSON_Delete(root);
    return limited;
}
