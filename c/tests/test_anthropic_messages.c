/*
 * test_anthropic_messages.c
 *
 * Offline tests of anthropic_messages.{h,c}: no network, no API key, no
 * money. The end-to-end Claude tests (retries, cost, headers on the wire)
 * are in test_openai_client.c, against its fake server on 127.0.0.1.
 *
 * Covers:
 *   - Which model ids count as Claude.
 *   - The schema sent to Claude: the keywords its structured outputs
 *     reject are removed at every depth, everything else (descriptions,
 *     enums, required, additionalProperties) is kept, and a property that
 *     is merely named like a keyword ("title", "minimum") is kept. Checked
 *     on the real prompts/decision.schema.json as well as a made-up one.
 *   - The request body: exactly model, max_tokens, system, messages and
 *     output_config, with no tools, temperature or thinking field.
 *   - Reading a reply: thinking blocks skipped, text blocks joined, usage
 *     summed over the cache fields, and each stop reason mapped (end_turn
 *     is a normal reply; refusal is a refusal; max_tokens and anything
 *     unknown are a truncation, never a HOLD).
 *   - Recognising the spend-limit 429, which must not be retried.
 */
#define _POSIX_C_SOURCE 200809L
#undef NDEBUG /* the checks below must run in every build type */

#include <assert.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anthropic_messages.h"
#include "openai_client.h"

/* ---- helpers ------------------------------------------------------------------ */

/* The real prompts/decision.schema.json, from the usual places relative to
 * the build directory, else from the source tree CMake passes in. */
static char *load_real_schema(void) {
    static const char *const candidates[] = {"../prompts", "prompts", "../../prompts"};
    char path[1024];
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        snprintf(path, sizeof(path), "%s/decision.schema.json", candidates[i]);
        char *text = openai_read_text_file(path);
        if (text != NULL) return text;
    }
#ifdef TEST_REPO_PROMPTS_DIR
    char *text = openai_read_text_file(TEST_REPO_PROMPTS_DIR "/decision.schema.json");
    if (text != NULL) return text;
#endif
    fprintf(stderr, "test_anthropic_messages: could not find prompts/decision.schema.json\n");
    exit(1);
}

/* Number of object members named `key` anywhere in the tree. */
static int count_key(const cJSON *node, const char *key) {
    int n = 0;
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        if (child->string != NULL && strcmp(child->string, key) == 0) n++;
        n += count_key(child, key);
    }
    return n;
}

static const cJSON *at(const cJSON *node, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(node, key);
    assert(v != NULL);
    return v;
}

static openai_response_t empty_response(void) {
    openai_response_t resp;
    memset(&resp, 0, sizeof(resp));
    return resp;
}

/* Parses a reply body and runs the reader on it. */
static int read_reply(const char *body, openai_response_t *resp, int *refusal, int *truncated) {
    cJSON *root = cJSON_Parse(body);
    assert(root != NULL);
    int ok = anthropic_extract_envelope(root, resp, refusal, truncated);
    cJSON_Delete(root);
    return ok;
}

/* ---- model ids ---------------------------------------------------------------- */

static void test_claude_model_ids(void) {
    assert(anthropic_is_claude_model("claude-haiku-5-5"));
    assert(anthropic_is_claude_model("claude-sonnet-5-5"));
    assert(!anthropic_is_claude_model("gpt-6-luna"));
    assert(!anthropic_is_claude_model("gpt-6.1-terra"));
    assert(!anthropic_is_claude_model("Claude-haiku-5-5")); /* model ids are lower case */
    assert(!anthropic_is_claude_model("claude"));
    assert(!anthropic_is_claude_model("codex-cli:claude-haiku-5-5"));
    assert(!anthropic_is_claude_model(""));
    assert(!anthropic_is_claude_model(NULL));
    printf("  ok   model ids starting with \"claude-\" are Claude, nothing else is\n");
}

/* ---- schema ------------------------------------------------------------------- */

static void test_real_schema_loses_only_unsupported_keywords(void) {
    char *original_text = load_real_schema();
    cJSON *original = cJSON_Parse(original_text);
    assert(original != NULL);
    /* The real schema does use the keywords Claude rejects. */
    assert(count_key(original, "maxLength") == 3 && count_key(original, "minLength") == 1);
    assert(count_key(original, "minimum") == 1 && count_key(original, "$schema") == 1);
    assert(count_key(original, "title") == 1);

    char *stripped_text = anthropic_schema_for_request(original_text);
    assert(stripped_text != NULL);
    cJSON *stripped = cJSON_Parse(stripped_text);
    assert(stripped != NULL);
    static const char *const gone[] = {"minLength", "maxLength", "minimum", "maximum", "multipleOf",
                                       "exclusiveMinimum", "exclusiveMaximum", "$schema", "title"};
    for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
        assert(count_key(stripped, gone[i]) == 0);
    }

    /* Everything else is kept as it was. */
    static const char *const kept[] = {"description", "enum", "required", "additionalProperties", "type",
                                       "properties", "items"};
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        assert(count_key(stripped, kept[i]) == count_key(original, kept[i]));
    }
    const cJSON *order = at(at(at(stripped, "properties"), "orders"), "items");
    const cJSON *reason = at(at(order, "properties"), "reason");
    assert(strstr(at(reason, "description")->valuestring, "at most 250 characters") != NULL);
    assert(cJSON_IsFalse(at(order, "additionalProperties")));
    assert(cJSON_GetArraySize(at(order, "required")) == 5);
    assert(cJSON_GetArraySize(at(at(at(order, "properties"), "market"), "enum")) == 2);
    assert(strcmp(at(at(at(order, "properties"), "shares"), "type")->valuestring, "integer") == 0);

    cJSON_Delete(stripped);
    cJSON_Delete(original);
    free(stripped_text);
    free(original_text);
    printf("  ok   real decision schema: only the keywords Claude rejects are removed\n");
}

static void test_schema_keywords_removed_at_every_depth_but_not_property_names(void) {
    static const char schema[] =
        "{\"title\":\"T\",\"type\":\"object\",\"additionalProperties\":false,"
        "\"properties\":{"
        "  \"title\":{\"type\":\"string\",\"maxLength\":9,\"description\":\"a property named title\"},"
        "  \"minimum\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":9,\"multipleOf\":3},"
        "  \"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"minLength\":1}},"
        "  \"either\":{\"anyOf\":[{\"type\":\"string\",\"maxLength\":3},{\"$ref\":\"#/$defs/n\"}]}"
        "},"
        "\"$defs\":{\"n\":{\"type\":\"number\",\"exclusiveMinimum\":0,\"exclusiveMaximum\":1}},"
        "\"required\":[\"title\",\"minimum\"]}";
    char *text = anthropic_schema_for_request(schema);
    assert(text != NULL);
    cJSON *s = cJSON_Parse(text);
    assert(s != NULL);

    assert(cJSON_GetObjectItemCaseSensitive(s, "title") == NULL); /* the keyword */
    const cJSON *props = at(s, "properties");
    const cJSON *title_prop = at(props, "title"); /* the property of the same name */
    assert(strcmp(at(title_prop, "description")->valuestring, "a property named title") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(title_prop, "maxLength") == NULL);
    const cJSON *minimum_prop = at(props, "minimum");
    assert(strcmp(at(minimum_prop, "type")->valuestring, "integer") == 0);
    assert(cJSON_GetArraySize(minimum_prop) == 1); /* minimum, maximum, multipleOf gone */
    assert(cJSON_GetObjectItemCaseSensitive(at(at(props, "tags"), "items"), "minLength") == NULL);
    const cJSON *first = cJSON_GetArrayItem(at(at(props, "either"), "anyOf"), 0);
    assert(cJSON_GetObjectItemCaseSensitive(first, "maxLength") == NULL);
    assert(strcmp(at(cJSON_GetArrayItem(at(at(props, "either"), "anyOf"), 1), "$ref")->valuestring,
                  "#/$defs/n") == 0);
    assert(cJSON_GetArraySize(at(at(s, "$defs"), "n")) == 1); /* only "type" is left */
    assert(cJSON_GetArraySize(at(s, "required")) == 2);

    cJSON_Delete(s);
    free(text);
    assert(anthropic_schema_for_request("{not json") == NULL);
    assert(anthropic_schema_for_request(NULL) == NULL);
    printf("  ok   keywords removed at every depth; properties named like keywords kept\n");
}

/* ---- request ------------------------------------------------------------------ */

static void test_request_body_shape(void) {
    char *schema = load_real_schema();
    openai_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.model_id = "claude-haiku-5-5";
    cfg.reasoning_effort = "high";
    cfg.use_anthropic = 1;
    cfg.max_output_tokens = 0; /* not set: the default applies */
    openai_request_t req;
    memset(&req, 0, sizeof(req));
    req.system_prompt = "system prompt text";
    req.user_prompt = "user prompt text";
    req.schema_json = schema;
    req.schema_name = "trading_decision";

    char *body = anthropic_build_request_body(&cfg, &req);
    assert(body != NULL);
    cJSON *root = cJSON_Parse(body);
    assert(root != NULL);

    /* Exactly these top-level fields: nothing that changes sampling or
     * thinking, and no tools. */
    static const char *const fields[] = {"model", "max_tokens", "system", "messages", "output_config"};
    assert(cJSON_GetArraySize(root) == 5);
    for (size_t i = 0; i < 5; i++) assert(cJSON_GetObjectItemCaseSensitive(root, fields[i]) != NULL);

    assert(strcmp(at(root, "model")->valuestring, "claude-haiku-5-5") == 0);
    assert(at(root, "max_tokens")->valueint == ANTHROPIC_DEFAULT_MAX_TOKENS && ANTHROPIC_DEFAULT_MAX_TOKENS == 16000);
    assert(strcmp(at(root, "system")->valuestring, "system prompt text") == 0);
    const cJSON *messages = at(root, "messages");
    assert(cJSON_GetArraySize(messages) == 1);
    const cJSON *user = cJSON_GetArrayItem(messages, 0);
    assert(strcmp(at(user, "role")->valuestring, "user") == 0);
    assert(strcmp(at(user, "content")->valuestring, "user prompt text") == 0);

    const cJSON *output_config = at(root, "output_config");
    assert(strcmp(at(output_config, "effort")->valuestring, "high") == 0);
    const cJSON *format = at(output_config, "format");
    assert(strcmp(at(format, "type")->valuestring, "json_schema") == 0);
    const cJSON *sent_schema = at(format, "schema");
    assert(count_key(sent_schema, "maxLength") == 0 && count_key(sent_schema, "$schema") == 0);
    assert(cJSON_GetObjectItemCaseSensitive(at(sent_schema, "properties"), "orders") != NULL);
    assert(cJSON_GetObjectItemCaseSensitive(format, "name") == NULL); /* OpenAI's field, not Claude's */
    cJSON_Delete(root);
    free(body);

    /* A configured max_tokens is used; an empty effort sends no effort. */
    cfg.max_output_tokens = 1234;
    cfg.reasoning_effort = "";
    body = anthropic_build_request_body(&cfg, &req);
    root = cJSON_Parse(body);
    assert(root != NULL && at(root, "max_tokens")->valueint == 1234);
    assert(cJSON_GetObjectItemCaseSensitive(at(root, "output_config"), "effort") == NULL);
    cJSON_Delete(root);
    free(body);

    /* A schema that is not JSON gives no body rather than an unchecked call. */
    req.schema_json = "{not json";
    assert(anthropic_build_request_body(&cfg, &req) == NULL);
    free(schema);
    printf("  ok   request body: model, max_tokens, system, one user message, output_config only\n");
}

/* ---- reply -------------------------------------------------------------------- */

static void test_normal_reply(void) {
    static const char body[] =
        "{\"id\":\"msg_01\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-haiku-5-5\","
        "\"content\":[{\"type\":\"thinking\",\"thinking\":\"{not the answer}\",\"signature\":\"sig\"},"
        "{\"type\":\"text\",\"text\":\"{\\\"orders\\\":[],\"},"
        "{\"type\":\"text\",\"text\":\"\\\"hold_reason\\\":\\\"flat\\\"}\"}],"
        "\"stop_reason\":\"end_turn\",\"stop_details\":null,"
        "\"usage\":{\"input_tokens\":100,\"cache_creation_input_tokens\":20,\"cache_read_input_tokens\":30,"
        "\"output_tokens\":40}}";
    openai_response_t resp = empty_response();
    int refusal = -1, truncated = -1;
    assert(read_reply(body, &resp, &refusal, &truncated) == 1);
    assert(refusal == 0 && truncated == 0);
    assert(strcmp(resp.request_id, "msg_01") == 0);
    assert(strcmp(resp.decision_json_text, "{\"orders\":[],\"hold_reason\":\"flat\"}") == 0);
    assert(resp.input_tokens == 150 && resp.output_tokens == 40); /* every input token is billed */
    assert(resp.error_message == NULL);
    openai_response_free(&resp);

    /* Missing or negative usage counts as zero, not as garbage. */
    static const char no_usage[] =
        "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":\"{}\"}],\"stop_reason\":\"stop_sequence\","
        "\"usage\":{\"input_tokens\":-5}}";
    resp = empty_response();
    assert(read_reply(no_usage, &resp, &refusal, &truncated) == 1 && refusal == 0 && truncated == 0);
    assert(resp.input_tokens == 0 && resp.output_tokens == 0 && resp.request_id == NULL);
    openai_response_free(&resp);
    printf("  ok   reply: thinking skipped, text joined, usage summed over cache fields\n");
}

static void test_refusal_reply(void) {
    static const char with_explanation[] =
        "{\"id\":\"msg_02\",\"type\":\"message\",\"content\":[],\"stop_reason\":\"refusal\","
        "\"stop_details\":{\"type\":\"refusal\",\"category\":\"cyber\",\"explanation\":\"not allowed\"},"
        "\"usage\":{\"input_tokens\":10,\"output_tokens\":2}}";
    openai_response_t resp = empty_response();
    int refusal = 0, truncated = 0;
    assert(read_reply(with_explanation, &resp, &refusal, &truncated) == 1);
    assert(refusal == 1 && truncated == 0);
    assert(strstr(resp.error_message, "refusal") != NULL && strstr(resp.error_message, "not allowed") != NULL);
    assert(resp.input_tokens == 10 && resp.output_tokens == 2); /* still billed */
    assert(resp.decision_json_text == NULL);
    openai_response_free(&resp);

    static const char with_category_only[] =
        "{\"type\":\"message\",\"content\":[],\"stop_reason\":\"refusal\","
        "\"stop_details\":{\"type\":\"refusal\",\"category\":\"bio\",\"explanation\":null}}";
    resp = empty_response();
    assert(read_reply(with_category_only, &resp, &refusal, &truncated) == 1 && refusal == 1);
    assert(strstr(resp.error_message, "category bio") != NULL);
    openai_response_free(&resp);
    printf("  ok   reply: stop_reason refusal is a refusal, with the reason in the message\n");
}

static void test_truncated_and_unknown_stops(void) {
    static const char max_tokens[] =
        "{\"type\":\"message\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"...\",\"signature\":\"s\"}],"
        "\"stop_reason\":\"max_tokens\",\"usage\":{\"input_tokens\":4000,\"output_tokens\":16000}}";
    openai_response_t resp = empty_response();
    int refusal = 0, truncated = 0;
    assert(read_reply(max_tokens, &resp, &refusal, &truncated) == 1);
    assert(truncated == 1 && refusal == 0);
    assert(strstr(resp.error_message, "max_tokens") != NULL && strstr(resp.error_message, "ANTHROPIC_MAX_TOKENS"));
    assert(resp.output_tokens == 16000 && resp.decision_json_text == NULL);
    openai_response_free(&resp);

    static const char pause_turn[] =
        "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":\"{}\"}],\"stop_reason\":\"pause_turn\"}";
    resp = empty_response();
    assert(read_reply(pause_turn, &resp, &refusal, &truncated) == 1 && truncated == 1 && refusal == 0);
    assert(strstr(resp.error_message, "'pause_turn'") != NULL);
    openai_response_free(&resp);

    static const char no_stop[] = "{\"type\":\"message\",\"content\":[]}";
    resp = empty_response();
    assert(read_reply(no_stop, &resp, &refusal, &truncated) == 1 && truncated == 1);
    assert(strstr(resp.error_message, "(missing)") != NULL);
    openai_response_free(&resp);
    printf("  ok   reply: max_tokens and unknown stop reasons are truncations, never a HOLD\n");
}

static void test_wrong_shapes_are_rejected(void) {
    static const char *const bodies[] = {
        "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}",
        "{\"type\":\"message\",\"content\":\"text instead of blocks\",\"stop_reason\":\"end_turn\"}",
        /* an OpenAI Responses reply sent to the Claude reader */
        "{\"id\":\"resp_x\",\"status\":\"completed\",\"output\":[]}",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        openai_response_t resp = empty_response();
        int refusal = -1, truncated = -1;
        assert(read_reply(bodies[i], &resp, &refusal, &truncated) == 0);
        assert(refusal == 0 && truncated == 0 && resp.decision_json_text == NULL);
        openai_response_free(&resp);
    }
    printf("  ok   reply: anything that is not a message is rejected\n");
}

static void test_spend_limit_body(void) {
    assert(anthropic_body_is_spend_limit(
        "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"spend limit\","
        "\"details\":{\"error_code\":\"enforced_spend_limit_reached\"}}}"));
    assert(!anthropic_body_is_spend_limit(
        "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"slow down\"}}"));
    assert(!anthropic_body_is_spend_limit(
        "{\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"details\":{\"error_code\":\"other\"}}}"));
    assert(!anthropic_body_is_spend_limit("not json"));
    assert(!anthropic_body_is_spend_limit(NULL));
    printf("  ok   spend-limit 429 recognised from error.details.error_code\n");
}

int main(void) {
    test_claude_model_ids();
    test_real_schema_loses_only_unsupported_keywords();
    test_schema_keywords_removed_at_every_depth_but_not_property_names();
    test_request_body_shape();
    test_normal_reply();
    test_refusal_reply();
    test_truncated_and_unknown_stops();
    test_wrong_shapes_are_rejected();
    test_spend_limit_body();
    printf("test_anthropic_messages: ALL TESTS PASSED\n");
    return 0;
}
