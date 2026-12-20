/*
 * openai_client.c
 *
 * Implementation notes / assumptions about the OpenAI Responses API
 * request/response shape (https://api.openai.com/v1/responses), encoded
 * here as comments since this module could not be compiled/exercised
 * against the real network in this environment (and must not be, per the
 * project's cost-safety rules -- DRY_RUN is the default and this task is
 * not supposed to spend money):
 *
 * Request body:
 *   {
 *     "model": "<model_id>",
 *     "input": [
 *       {"role": "system", "content": [{"type": "input_text", "text": "..."}]},
 *       {"role": "user",   "content": [{"type": "input_text", "text": "..."}]}
 *     ],
 *     "reasoning": {"effort": "low"},
 *     "text": {
 *       "format": {
 *         "type": "json_schema",
 *         "name": "<schema_name>",
 *         "schema": { ...decision.schema.json contents... },
 *         "strict": true
 *       }
 *     }
 *   }
 *
 * Response body (success):
 *   {
 *     "id": "resp_...",
 *     "status": "completed" | "incomplete" | "failed",
 *     "incomplete_details": {"reason": "max_output_tokens"},   -- only if incomplete
 *     "usage": {"input_tokens": N, "output_tokens": N, "total_tokens": N},
 *     "output": [
 *       {"type": "message", "role": "assistant", "content": [
 *         {"type": "output_text", "text": "<the decision JSON as a string>"}
 *         -- OR --
 *         {"type": "refusal", "refusal": "<why the model refused>"}
 *       ]}
 *     ]
 *   }
 *
 * Non-2xx HTTP responses carry {"error": {"message": "...", "type": "...",
 * "code": "..."}} and are treated as API_ERROR (or TIMEOUT when curl itself
 * reports a timeout rather than an HTTP response at all).
 *
 * Division of validation responsibility (see also decision_validate.h):
 *   - This file does STRUCTURAL parsing: is the output_text valid JSON,
 *     does it have the right keys/types, is `action` one of BUY/SELL, is
 *     `shares` a JSON number that is a positive integer. Any failure here
 *     is OPENAI_STATUS_JSON_PARSE_ERROR -- the response did not even take
 *     the shape of a decision.
 *   - agent_runner.c additionally re-runs decision_validate_result() on
 *     the structurally-parsed decision as the authoritative, independently
 *     unit-tested schema-validation layer (catching e.g. 251-character
 *     reasons that are structurally fine strings but violate the
 *     250-codepoint business rule). This is intentional defense in depth,
 *     not redundant busywork: the two layers are tested separately and
 *     either one changing shouldn't silently disable the other.
 */
/* clock_gettime()/CLOCK_MONOTONIC are POSIX extensions, not part of
 * strict C17 -- request them explicitly before any system header is
 * pulled in by the includes below. */
#define _POSIX_C_SOURCE 200809L

#include "openai_client.h"

#include <curl/curl.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "anthropic_messages.h"
#include "codex_backend.h"
#include "hashutil.h"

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

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int env_bool(const char *name, int default_value) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        return default_value;
    }
    if (strcmp(v, "false") == 0 || strcmp(v, "False") == 0 || strcmp(v, "FALSE") == 0 ||
        strcmp(v, "0") == 0) {
        return 0;
    }
    if (strcmp(v, "true") == 0 || strcmp(v, "True") == 0 || strcmp(v, "TRUE") == 0 ||
        strcmp(v, "1") == 0) {
        return 1;
    }
    /* Unrecognized value: fail safe. DRY_RUN in particular must default to
     * "on" rather than silently permit a real paid call. */
    return default_value;
}

static int env_int(const char *name, int default_value) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        return default_value;
    }
    char *end = NULL;
    long parsed = strtol(v, &end, 10);
    if (end == v) {
        return default_value;
    }
    return (int)parsed;
}

/* ---- config --------------------------------------------------------------- */

openai_client_config_t openai_client_config_from_env(void) {
    openai_client_config_t cfg;
    const char *model = getenv("OPENAI_MODEL");
    cfg.model_id = xstrdup_or_empty((model != NULL && model[0] != '\0') ? model : "gpt-6.1-terra");

    /* The model decides the provider, and each provider reads only its own
     * key and URL: an OpenAI key is never sent to Anthropic, or the
     * reverse, whatever else .env holds. */
    const char *backend_for_provider = getenv("LLM_BACKEND");
    int codex = backend_for_provider != NULL && strcmp(backend_for_provider, "codex") == 0;
    cfg.use_anthropic = !codex && anthropic_is_claude_model(cfg.model_id);
    const char *key = getenv(cfg.use_anthropic ? "ANTHROPIC_API_KEY" : "OPENAI_API_KEY");
    cfg.api_key = (key != NULL && key[0] != '\0') ? xstrdup(key) : NULL;

    const char *base_url = getenv(cfg.use_anthropic ? "ANTHROPIC_BASE_URL" : "OPENAI_BASE_URL");
    const char *default_url = cfg.use_anthropic ? ANTHROPIC_DEFAULT_BASE_URL : "https://api.openai.com/v1/responses";
    cfg.base_url = xstrdup_or_empty((base_url != NULL && base_url[0] != '\0') ? base_url : default_url);

    cfg.max_output_tokens = env_int("ANTHROPIC_MAX_TOKENS", ANTHROPIC_DEFAULT_MAX_TOKENS);
    if (cfg.max_output_tokens < 1 || cfg.max_output_tokens > ANTHROPIC_MAX_TOKENS_LIMIT) {
        fprintf(stderr, "[openai_client] ANTHROPIC_MAX_TOKENS=%d is outside 1..%d; using %d\n",
                cfg.max_output_tokens, ANTHROPIC_MAX_TOKENS_LIMIT, ANTHROPIC_DEFAULT_MAX_TOKENS);
        cfg.max_output_tokens = ANTHROPIC_DEFAULT_MAX_TOKENS;
    }

    const char *effort = getenv("OPENAI_REASONING_EFFORT");
    cfg.reasoning_effort = xstrdup_or_empty((effort != NULL && effort[0] != '\0') ? effort : "low");
    cfg.structured_outputs = 1;
    cfg.request_timeout_seconds = env_int("REQUEST_TIMEOUT_SECONDS", 120);
    /* Enough retries for a rate-limited call to outlast a busy minute;
     * the total wait per call is bounded separately (see
     * OPENAI_RETRY_MAX_TOTAL_WAIT_MS in openai_client.h). */
    cfg.max_retries = env_int("OPENAI_MAX_RETRIES", OPENAI_DEFAULT_MAX_RETRIES);
    if (cfg.max_retries < 0 || cfg.max_retries > OPENAI_MAX_RETRIES_LIMIT) {
        int clamped = cfg.max_retries < 0 ? 0 : OPENAI_MAX_RETRIES_LIMIT;
        fprintf(stderr, "[openai_client] OPENAI_MAX_RETRIES=%d is outside 0..%d; using %d\n", cfg.max_retries,
                OPENAI_MAX_RETRIES_LIMIT, clamped);
        cfg.max_retries = clamped;
    }

    /* Safe-by-default: DRY_RUN defaults to true (1) whenever unset or
     * unparseable. A real call requires an explicit "false"/"0". */
    cfg.dry_run = env_bool("DRY_RUN", 1);

    /* LLM_BACKEND=codex: trial runs through the local Codex CLI instead of
     * the paid API. The logged model_id is prefixed so these rows can
     * never be mistaken for API results. */
    const char *backend = getenv("LLM_BACKEND");
    cfg.use_codex_backend = (backend != NULL && strcmp(backend, "codex") == 0);
    cfg.codex_model = NULL;
    if (cfg.use_codex_backend) {
        const char *codex_model = getenv("CODEX_MODEL");
        cfg.codex_model = xstrdup((codex_model != NULL && codex_model[0] != '\0') ? codex_model : cfg.model_id);
        size_t needed = strlen("codex-cli:") + strlen(cfg.codex_model) + 1;
        char *labelled = (char *)malloc(needed);
        if (labelled != NULL) {
            snprintf(labelled, needed, "codex-cli:%s", cfg.codex_model);
            free(cfg.model_id);
            cfg.model_id = labelled;
        }
    }

    return cfg;
}

void openai_client_config_free(openai_client_config_t *cfg) {
    if (cfg == NULL) {
        return;
    }
    free(cfg->api_key);
    free(cfg->base_url);
    free(cfg->model_id);
    free(cfg->reasoning_effort);
    free(cfg->codex_model);
    cfg->codex_model = NULL;
    cfg->api_key = NULL;
    cfg->base_url = NULL;
    cfg->model_id = NULL;
    cfg->reasoning_effort = NULL;
}

/* ---- response lifecycle --------------------------------------------------- */

static void openai_response_init(openai_response_t *resp) {
    resp->status = OPENAI_STATUS_API_ERROR;
    resp->request_id = NULL;
    resp->raw_response_json = NULL;
    resp->decision_json_text = NULL;
    decision_result_init(&resp->decision);
    resp->decision_parsed = 0;
    resp->input_tokens = 0;
    resp->output_tokens = 0;
    resp->cost_usd = 0.0;
    resp->retry_count = 0;
    resp->latency_ms = 0;
    resp->error_message = NULL;
}

void openai_response_free(openai_response_t *resp) {
    if (resp == NULL) {
        return;
    }
    free(resp->request_id);
    free(resp->raw_response_json);
    free(resp->decision_json_text);
    decision_result_free(&resp->decision);
    free(resp->error_message);
    resp->request_id = NULL;
    resp->raw_response_json = NULL;
    resp->decision_json_text = NULL;
    resp->error_message = NULL;
    resp->decision_parsed = 0;
}

const char *openai_status_to_string(openai_call_status_t status) {
    switch (status) {
        case OPENAI_STATUS_OK:
            return "OK";
        case OPENAI_STATUS_DRY_RUN:
            return "DRY_RUN";
        case OPENAI_STATUS_API_ERROR:
            return "API_ERROR";
        case OPENAI_STATUS_TIMEOUT:
            return "TIMEOUT";
        case OPENAI_STATUS_JSON_PARSE_ERROR:
            return "JSON_PARSE_ERROR";
        case OPENAI_STATUS_SCHEMA_INVALID:
            return "SCHEMA_INVALID";
        case OPENAI_STATUS_REFUSAL:
            return "REFUSAL";
        case OPENAI_STATUS_TRUNCATED:
            return "TRUNCATED";
        case OPENAI_STATUS_BUDGET_EXCEEDED:
            return "BUDGET_EXCEEDED";
        case OPENAI_STATUS_MISSING_API_KEY:
            return "MISSING_API_KEY";
        case OPENAI_STATUS_LOCAL_ERROR:
            return "LOCAL_ERROR";
        default:
            return "UNKNOWN";
    }
}

/* ---- file I/O --------------------------------------------------------------- */

char *openai_read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t read_count = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[read_count] = '\0';
    return buf;
}

/* ---- DRY_RUN fixed fake response -------------------------------------------- */

static void fill_dry_run_response(openai_response_t *resp) {
    resp->status = OPENAI_STATUS_DRY_RUN;
    resp->request_id = xstrdup("dryrun-no-request-sent");
    resp->decision_json_text =
        xstrdup("{\"orders\":[],\"hold_reason\":"
                "\"DRY_RUN fixed decision: no real model call was made; holding by "
                "construction so the pipeline can be exercised end-to-end at zero cost.\"}");
    resp->raw_response_json = xstrdup(
        "{\"id\":\"dryrun-no-request-sent\",\"status\":\"completed\","
        "\"usage\":{\"input_tokens\":0,\"output_tokens\":0,\"total_tokens\":0},"
        "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"content\":"
        "[{\"type\":\"output_text\",\"text\":\"(see decision_json_text; omitted "
        "here to avoid double-escaping)\"}]}]}");
    decision_result_init_hold(
        &resp->decision,
        "DRY_RUN fixed decision: no real model call was made; holding by construction "
        "so the pipeline can be exercised end-to-end at zero cost.");
    resp->decision_parsed = 1;
    resp->input_tokens = 0;
    resp->output_tokens = 0;
    resp->cost_usd = 0.0;
    resp->retry_count = 0;
}

/* ---- request body construction ---------------------------------------------- */

static cJSON *build_input_message(const char *role, const char *text) {
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", role);
    cJSON *content = cJSON_CreateArray();
    cJSON *part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "type", "input_text");
    cJSON_AddStringToObject(part, "text", text != NULL ? text : "");
    cJSON_AddItemToArray(content, part);
    cJSON_AddItemToObject(msg, "content", content);
    return msg;
}

/* Returns a heap-allocated JSON request body string, or NULL on failure
 * (invalid schema_json, allocation failure). Caller must free() it.
 *
 * The body deliberately carries no "tools" / "tool_choice" field: the
 * agent may only use what is in its two text messages, all of which is
 * prepared offline before the backtest. tests/test_openai_client.c pins
 * this shape, so adding a tool here fails the test suite. */
char *openai_client_build_request_body(const openai_client_config_t *cfg, const openai_request_t *req) {
    cJSON *schema = cJSON_Parse(req->schema_json);
    if (schema == NULL) {
        return NULL; /* decision.schema.json itself is malformed -- local error */
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", cfg->model_id);

    cJSON *input = cJSON_CreateArray();
    cJSON_AddItemToArray(input, build_input_message("system", req->system_prompt));
    cJSON_AddItemToArray(input, build_input_message("user", req->user_prompt));
    cJSON_AddItemToObject(root, "input", input);

    cJSON *reasoning = cJSON_CreateObject();
    cJSON_AddStringToObject(reasoning, "effort", cfg->reasoning_effort);
    cJSON_AddItemToObject(root, "reasoning", reasoning);

    cJSON *format = cJSON_CreateObject();
    cJSON_AddStringToObject(format, "type", "json_schema");
    cJSON_AddStringToObject(format, "name",
                             req->schema_name != NULL ? req->schema_name : "trading_decision");
    cJSON_AddItemToObject(format, "schema", schema); /* ownership transferred to format */
    cJSON_AddBoolToObject(format, "strict", cfg->structured_outputs ? 1 : 0);

    cJSON *text = cJSON_CreateObject();
    cJSON_AddItemToObject(text, "format", format);
    cJSON_AddItemToObject(root, "text", text);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root); /* also frees schema, input, reasoning, format, text */
    return out;
}

/* ---- HTTP transport --------------------------------------------------------- */

struct curl_buf {
    char *data;
    size_t len;
};

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    struct curl_buf *buf = (struct curl_buf *)userp;
    char *ptr = (char *)realloc(buf->data, buf->len + realsize + 1);
    if (ptr == NULL) {
        return 0; /* signals error to libcurl */
    }
    buf->data = ptr;
    memcpy(&(buf->data[buf->len]), contents, realsize);
    buf->len += realsize;
    buf->data[buf->len] = '\0';
    return realsize;
}

/* The two response headers that tell a client when to come back. Only
 * these are kept; nothing from the response headers is ever logged
 * verbatim, and the API key only ever travels in request headers. */
typedef struct {
    char retry_after[128];
    char retry_after_ms[64];
} retry_hints_t;

/* If the header line is "<name>: value", copies the trimmed value into
 * out (left empty when it does not fit). */
static void capture_header(const char *line, size_t len, const char *name, char *out, size_t out_size) {
    size_t name_len = strlen(name);
    if (len <= name_len || line[name_len] != ':' || strncasecmp(line, name, name_len) != 0) {
        return;
    }
    const char *v = line + name_len + 1;
    const char *end = line + len;
    while (v < end && (*v == ' ' || *v == '\t')) {
        v++;
    }
    while (end > v && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    size_t vlen = (size_t)(end - v);
    if (vlen >= out_size) {
        out[0] = '\0';
        return;
    }
    memcpy(out, v, vlen);
    out[vlen] = '\0';
}

static size_t curl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    size_t len = size * nitems;
    retry_hints_t *hints = (retry_hints_t *)userdata;
    if (len >= 5 && strncmp(buffer, "HTTP/", 5) == 0) {
        /* A new response (after a redirect or a 100 Continue): forget the
         * previous one's headers. */
        hints->retry_after[0] = '\0';
        hints->retry_after_ms[0] = '\0';
        return len;
    }
    capture_header(buffer, len, "retry-after-ms", hints->retry_after_ms, sizeof(hints->retry_after_ms));
    capture_header(buffer, len, "retry-after", hints->retry_after, sizeof(hints->retry_after));
    return len;
}

/* Performs exactly one HTTP attempt. Returns the libcurl result code;
 * *out_http_status is set when a response was actually received;
 * *out_body is a heap string owned by the caller (may be empty but not
 * NULL on success); *out_hints receives the Retry-After headers, if any. */
static CURLcode perform_once(const openai_client_config_t *cfg, const char *body,
                              long *out_http_status, char **out_body, retry_hints_t *out_hints) {
    out_hints->retry_after[0] = '\0';
    out_hints->retry_after_ms[0] = '\0';
    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        return CURLE_FAILED_INIT;
    }

    struct curl_buf response_buf = {NULL, 0};

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    /* The API key is placed ONLY in this header buffer, which libcurl owns
     * and which this function never logs or copies elsewhere. OpenAI takes
     * it as a bearer token, Anthropic as x-api-key plus a version header. */
    char auth_header[1024];
    if (cfg->use_anthropic) {
        snprintf(auth_header, sizeof(auth_header), "x-api-key: %s", cfg->api_key != NULL ? cfg->api_key : "");
        headers = curl_slist_append(headers, "anthropic-version: " ANTHROPIC_API_VERSION);
    } else {
        snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s",
                  cfg->api_key != NULL ? cfg->api_key : "");
    }
    headers = curl_slist_append(headers, auth_header);

    curl_easy_setopt(curl, CURLOPT_URL, cfg->base_url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&response_buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, (void *)out_hints);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)cfg->request_timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, out_http_status);
    } else {
        *out_http_status = 0;
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    *out_body = response_buf.data; /* may be NULL if nothing was ever written */
    return res;
}

static int curl_error_is_retryable(CURLcode code) {
    return code == CURLE_OPERATION_TIMEDOUT || code == CURLE_COULDNT_CONNECT ||
           code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_SEND_ERROR ||
           code == CURLE_RECV_ERROR;
}

static int http_status_is_retryable(long status) {
    return status == 429 || (status >= 500 && status < 600);
}

/* A 429 can also mean "out of credit" rather than "slow down". OpenAI
 * marks that case with error code/type "insufficient_quota"; retrying it
 * only wastes minutes per call. */
static int body_is_insufficient_quota(const char *body) {
    if (body == NULL) {
        return 0;
    }
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return 0;
    }
    int quota = 0;
    cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (cJSON_IsObject(err)) {
        cJSON *code = cJSON_GetObjectItemCaseSensitive(err, "code");
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        quota = (cJSON_IsString(code) && strcmp(code->valuestring, "insufficient_quota") == 0) ||
                (cJSON_IsString(type) && strcmp(type->valuestring, "insufficient_quota") == 0);
    }
    cJSON_Delete(root);
    return quota;
}

/* ---- retry delay ------------------------------------------------------------- */

long openai_retry_delay_ms(int attempt, long server_hint_ms, double jitter01) {
    if (server_hint_ms >= 0) {
        return server_hint_ms > OPENAI_RETRY_SERVER_HINT_CAP_MS ? OPENAI_RETRY_SERVER_HINT_CAP_MS : server_hint_ms;
    }
    if (attempt < 1) {
        attempt = 1;
    }
    long nominal = OPENAI_RETRY_BASE_MS;
    for (int i = 1; i < attempt && nominal < OPENAI_RETRY_BACKOFF_CAP_MS; i++) {
        nominal *= 2;
    }
    if (nominal > OPENAI_RETRY_BACKOFF_CAP_MS) {
        nominal = OPENAI_RETRY_BACKOFF_CAP_MS;
    }
    if (!(jitter01 >= 0.0)) { /* also catches NaN */
        jitter01 = 0.0;
    }
    if (jitter01 >= 1.0) {
        jitter01 = 0.999999;
    }
    long half = nominal / 2;
    return half + (long)(jitter01 * (double)(nominal - half));
}

/* Non-negative decimal number, digits with at most one '.', optional
 * surrounding blanks. Rejects signs, exponents, hex, "inf", "nan". */
static int parse_plain_decimal(const char *s, double *out) {
    if (s == NULL) {
        return 0;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    const char *p = s;
    int digits = 0, dots = 0;
    for (; *p != '\0' && *p != ' ' && *p != '\t'; p++) {
        if (*p >= '0' && *p <= '9') {
            digits++;
        } else if (*p == '.' && dots == 0) {
            dots++;
        } else {
            return 0;
        }
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (digits == 0 || *p != '\0') {
        return 0;
    }
    *out = strtod(s, NULL);
    return 1;
}

/* Rounds a non-negative number of milliseconds up to a long, clamped to
 * 10^9 ms (about 11 days, far beyond any cap) so it cannot overflow. */
static long ceil_ms(double ms) {
    if (ms > 1e9) {
        return 1000000000L;
    }
    long whole = (long)ms;
    return (double)whole < ms ? whole + 1 : whole;
}

long openai_parse_retry_after_ms(const char *value) {
    double v;
    if (!parse_plain_decimal(value, &v)) {
        return -1;
    }
    return ceil_ms(v);
}

long openai_parse_retry_after(const char *value, long long now_epoch_seconds) {
    if (value == NULL) {
        return -1;
    }
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    double seconds;
    if (parse_plain_decimal(value, &seconds)) {
        return ceil_ms(seconds * 1000.0);
    }
    /* HTTP-date ("Wed, 21 Oct 2015 07:28:00 GMT", and the obsolete RFC 850
     * and asctime forms, which libcurl also parses). Every form starts
     * with a day name, so anything else is not tried as a date. */
    if (!((*value >= 'A' && *value <= 'Z') || (*value >= 'a' && *value <= 'z'))) {
        return -1;
    }
    time_t when = curl_getdate(value, NULL);
    if (when == (time_t)-1) {
        return -1;
    }
    long long diff = (long long)when - now_epoch_seconds;
    if (diff <= 0) {
        return 0;
    }
    return ceil_ms((double)diff * 1000.0);
}

/* The server's instruction for the next wait, in ms, or -1 if none. */
static long server_hint_ms(const retry_hints_t *hints, const char **source) {
    long ms = openai_parse_retry_after_ms(hints->retry_after_ms);
    if (ms >= 0) {
        *source = "server retry-after-ms";
        return ms;
    }
    ms = openai_parse_retry_after(hints->retry_after, (long long)time(NULL));
    if (ms >= 0) {
        *source = "server Retry-After";
        return ms;
    }
    *source = "backoff";
    return -1;
}

/* ---- sleeping and jitter -------------------------------------------------------- */

static void real_sleep_ms(long ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static openai_sleep_fn_t g_sleep_fn = real_sleep_ms;

void openai_client_set_sleep_fn(openai_sleep_fn_t fn) { g_sleep_fn = fn != NULL ? fn : real_sleep_ms; }

/* Uniform in [0, 1). Seeded per process from the clock and the pid, so
 * twenty runners hit by the same 429 do not all come back together. */
static double next_jitter(void) {
    static uint64_t state = 0;
    if (state == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        state = ((uint64_t)ts.tv_nsec << 20) ^ (uint64_t)ts.tv_sec ^ ((uint64_t)getpid() << 40) ^
                0x9E3779B97F4A7C15ULL;
    }
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    uint64_t r = (state * 0x2545F4914F6CDD1DULL) >> 11; /* 53 random bits */
    return (double)r / 9007199254740992.0;              /* 2^53 */
}

/* ---- response parsing -------------------------------------------------------- */

/* Extracts output_text / refusal text and usage from a parsed response
 * envelope. Returns 1 on a usable (possibly refusal/truncated) parse, 0 if
 * the envelope itself does not look like a Responses API object at all. */
static int extract_envelope(cJSON *root, openai_response_t *resp, int *out_is_refusal,
                             int *out_is_truncated) {
    *out_is_refusal = 0;
    *out_is_truncated = 0;

    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsString(id)) {
        resp->request_id = xstrdup(id->valuestring);
    }

    cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (cJSON_IsString(status) && strcmp(status->valuestring, "incomplete") == 0) {
        *out_is_truncated = 1;
    }

    cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    if (cJSON_IsObject(usage)) {
        cJSON *in_tok = cJSON_GetObjectItemCaseSensitive(usage, "input_tokens");
        cJSON *out_tok = cJSON_GetObjectItemCaseSensitive(usage, "output_tokens");
        if (cJSON_IsNumber(in_tok)) {
            resp->input_tokens = (long)in_tok->valuedouble;
        }
        if (cJSON_IsNumber(out_tok)) {
            resp->output_tokens = (long)out_tok->valuedouble;
        }
    }

    cJSON *output = cJSON_GetObjectItemCaseSensitive(root, "output");
    if (!cJSON_IsArray(output)) {
        return 0;
    }

    cJSON *item = NULL;
    cJSON_ArrayForEach(item, output) {
        cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
        if (!cJSON_IsString(type) || strcmp(type->valuestring, "message") != 0) {
            continue;
        }
        cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
        if (!cJSON_IsArray(content)) {
            continue;
        }
        cJSON *part = NULL;
        cJSON_ArrayForEach(part, content) {
            cJSON *part_type = cJSON_GetObjectItemCaseSensitive(part, "type");
            if (!cJSON_IsString(part_type)) {
                continue;
            }
            if (strcmp(part_type->valuestring, "output_text") == 0) {
                cJSON *text = cJSON_GetObjectItemCaseSensitive(part, "text");
                if (cJSON_IsString(text)) {
                    free(resp->decision_json_text);
                    resp->decision_json_text = xstrdup(text->valuestring);
                }
            } else if (strcmp(part_type->valuestring, "refusal") == 0) {
                *out_is_refusal = 1;
                cJSON *refusal_text = cJSON_GetObjectItemCaseSensitive(part, "refusal");
                if (cJSON_IsString(refusal_text)) {
                    free(resp->error_message);
                    resp->error_message = xstrdup(refusal_text->valuestring);
                }
            }
        }
    }

    return 1;
}

/* Parses resp->decision_json_text (the model's own JSON) into
 * resp->decision. Returns 1 on a structurally valid decision, 0 otherwise
 * (resp->error_message is set to describe the problem). This intentionally
 * only checks STRUCTURE/TYPES, per the division-of-responsibility comment
 * at the top of this file; business-rule validation (lengths etc.) is
 * agent_runner's job via decision_validate_result(). */
static int parse_decision_json(openai_response_t *resp) {
    if (resp->decision_json_text == NULL) {
        resp->error_message = xstrdup("no output_text found in response");
        return 0;
    }

    cJSON *root = cJSON_Parse(resp->decision_json_text);
    if (root == NULL) {
        resp->error_message = xstrdup("decision output_text is not valid JSON");
        return 0;
    }

    int ok = 1;
    decision_result_t parsed;
    decision_result_init(&parsed);

    cJSON *orders = cJSON_GetObjectItemCaseSensitive(root, "orders");
    cJSON *hold_reason = cJSON_GetObjectItemCaseSensitive(root, "hold_reason");

    if (!cJSON_IsArray(orders) || !cJSON_IsString(hold_reason)) {
        resp->error_message = xstrdup("decision JSON missing 'orders' array or 'hold_reason' string");
        ok = 0;
    }

    if (ok) {
        cJSON *order_item = NULL;
        cJSON_ArrayForEach(order_item, orders) {
            cJSON *market = cJSON_GetObjectItemCaseSensitive(order_item, "market");
            cJSON *ticker = cJSON_GetObjectItemCaseSensitive(order_item, "ticker");
            cJSON *action = cJSON_GetObjectItemCaseSensitive(order_item, "action");
            cJSON *shares = cJSON_GetObjectItemCaseSensitive(order_item, "shares");
            cJSON *reason = cJSON_GetObjectItemCaseSensitive(order_item, "reason");

            if (!cJSON_IsString(market) || !cJSON_IsString(ticker) || !cJSON_IsString(action) ||
                !cJSON_IsNumber(shares) || !cJSON_IsString(reason)) {
                resp->error_message = xstrdup("decision order has a missing or wrongly-typed field");
                ok = 0;
                break;
            }

            decision_action_t action_val;
            if (!decision_action_from_string(action->valuestring, &action_val)) {
                resp->error_message = xstrdup("decision order 'action' is not BUY or SELL");
                ok = 0;
                break;
            }

            long shares_val;
            if (!decision_validate_shares_number(shares->valuedouble, &shares_val)) {
                resp->error_message = xstrdup("decision order 'shares' is not a positive integer");
                ok = 0;
                break;
            }

            if (decision_result_add_order(&parsed, market->valuestring, ticker->valuestring,
                                           action_val, shares_val, reason->valuestring) != 0) {
                resp->error_message = xstrdup("out of memory while parsing decision orders");
                ok = 0;
                break;
            }
        }
    }

    if (ok) {
        if (decision_result_set_hold_reason(&parsed, hold_reason->valuestring) != 0) {
            resp->error_message = xstrdup("out of memory while parsing hold_reason");
            ok = 0;
        }
    }

    cJSON_Delete(root);

    if (!ok) {
        decision_result_free(&parsed);
        return 0;
    }

    decision_result_free(&resp->decision);
    resp->decision = parsed;
    return 1;
}

/* ---- the one entry point ------------------------------------------------------ */

openai_response_t openai_client_send(const openai_client_config_t *cfg,
                                      const openai_request_t *req,
                                      const budget_config_t *budget_cfg,
                                      budget_state_t *budget_state) {
    openai_response_t resp;
    openai_response_init(&resp);

    long start = now_ms();

    if (cfg->dry_run) {
        fill_dry_run_response(&resp);
        resp.latency_ms = now_ms() - start;
        return resp;
    }

    if (!budget_can_send(budget_cfg, budget_state)) {
        resp.status = OPENAI_STATUS_BUDGET_EXCEEDED;
        resp.error_message = xstrdup(budget_cfg->bad_rate_variable != NULL
                                         ? "budget gate denied this request: a token price variable "
                                           "(INPUT_/OUTPUT_USD_PER_MILLION_TOKENS) is not a valid number"
                                         : "budget gate denied this request "
                                           "(MAX_TOTAL_COST_USD / MAX_REQUESTS / "
                                           "MAX_CONCURRENT_REQUESTS)");
        resp.latency_ms = now_ms() - start;
        return resp;
    }

    if (cfg->use_codex_backend) {
        /* Same contract as the API path below: only a clean, parseable
         * decision becomes OPENAI_STATUS_OK; every failure keeps its own
         * status and never turns into a HOLD. */
        codex_result_t cx = codex_backend_run(cfg, req);
        resp.latency_ms = now_ms() - start;
        resp.request_id = cx.thread_id;
        resp.raw_response_json = cx.raw_events;
        resp.decision_json_text = cx.decision_json_text;
        resp.input_tokens = cx.input_tokens;
        resp.output_tokens = cx.output_tokens;
        resp.cost_usd = 0.0; /* billed to the Codex subscription, not per token */

        if (cx.attempted) {
            /* Counts toward MAX_REQUESTS; adds no cost. */
            budget_record_usage(budget_cfg, budget_state, 0, 0);
        }
        if (cx.status != OPENAI_STATUS_OK) {
            resp.status = cx.status;
            resp.error_message = cx.error_message != NULL ? cx.error_message
                                                           : xstrdup("codex backend failed");
            return resp;
        }
        free(cx.error_message);
        if (!parse_decision_json(&resp)) {
            resp.status = OPENAI_STATUS_JSON_PARSE_ERROR;
            return resp;
        }
        resp.decision_parsed = 1;
        resp.status = OPENAI_STATUS_OK;
        return resp;
    }

    const char *api_name = cfg->use_anthropic ? "Anthropic Messages API" : "OpenAI Responses API";

    if (cfg->api_key == NULL || cfg->api_key[0] == '\0') {
        resp.status = OPENAI_STATUS_MISSING_API_KEY;
        resp.error_message = xstrdup(cfg->use_anthropic ? "DRY_RUN is false but ANTHROPIC_API_KEY is not set"
                                                         : "DRY_RUN is false but OPENAI_API_KEY is not set");
        resp.latency_ms = now_ms() - start;
        return resp;
    }

    char *body = cfg->use_anthropic ? anthropic_build_request_body(cfg, req)
                                    : openai_client_build_request_body(cfg, req);
    if (body == NULL) {
        resp.status = OPENAI_STATUS_LOCAL_ERROR;
        resp.error_message = xstrdup("failed to build request body (schema_json malformed?)");
        resp.latency_ms = now_ms() - start;
        return resp;
    }

    budget_enter_flight(budget_state);

    int attempt = 0;
    int max_retries = cfg->max_retries < 0 ? 0 : cfg->max_retries;
    long waited_ms = 0;
    int out_of_quota = 0;
    CURLcode curl_code = CURLE_OK;
    long http_status = 0;
    char *response_body = NULL;
    retry_hints_t hints;

    for (;;) {
        free(response_body);
        response_body = NULL;
        curl_code = perform_once(cfg, body, &http_status, &response_body, &hints);

        if (curl_code == CURLE_OK && http_status >= 200 && http_status < 300) {
            break; /* success */
        }

        int retryable = curl_error_is_retryable(curl_code) ||
                         (curl_code == CURLE_OK && http_status_is_retryable(http_status));
        /* OpenAI's insufficient_quota and Anthropic's monthly spend limit
         * both come as a 429 that no wait can fix. */
        if (retryable && curl_code == CURLE_OK && http_status == 429 &&
            (cfg->use_anthropic ? anthropic_body_is_spend_limit(response_body)
                                : body_is_insufficient_quota(response_body))) {
            out_of_quota = 1;
            retryable = 0;
        }

        if (!retryable || attempt >= max_retries) {
            break;
        }

        /* What failed, for the one stderr line per wait. Never includes the
         * API key: only the status code or libcurl's own error text. */
        char what[160];
        if (curl_code == CURLE_OK) {
            snprintf(what, sizeof(what), "HTTP %ld", http_status);
        } else {
            snprintf(what, sizeof(what), "connection error \"%s\"", curl_easy_strerror(curl_code));
        }

        long remaining = OPENAI_RETRY_MAX_TOTAL_WAIT_MS - waited_ms;
        if (remaining <= 0) {
            fprintf(stderr,
                    "[openai_client] %s on attempt %d of %d; giving up: this call has already waited %ld s, "
                    "the per-call limit\n",
                    what, attempt + 1, max_retries + 1, waited_ms / 1000L);
            break;
        }
        const char *source = "backoff";
        long hint = server_hint_ms(&hints, &source);
        long delay = openai_retry_delay_ms(attempt + 1, hint, next_jitter());
        const char *note = "";
        if (delay > remaining) {
            delay = remaining;
            note = ", shortened to the per-call wait limit";
        }

        attempt++;
        resp.retry_count = attempt;
        fprintf(stderr, "[openai_client] %s on attempt %d of %d; waiting %.1f s before retry %d of %d (%s%s)\n",
                what, attempt, max_retries + 1, (double)delay / 1000.0, attempt, max_retries, source, note);
        fflush(stderr);
        g_sleep_fn(delay);
        waited_ms += delay;
    }

    budget_leave_flight(budget_state);
    free(body);

    resp.latency_ms = now_ms() - start;

    if (curl_code != CURLE_OK) {
        resp.status = (curl_code == CURLE_OPERATION_TIMEDOUT) ? OPENAI_STATUS_TIMEOUT
                                                                  : OPENAI_STATUS_API_ERROR;
        resp.error_message = xstrdup(curl_easy_strerror(curl_code));
        free(response_body);
        return resp;
    }

    resp.raw_response_json = response_body; /* ownership transferred */

    if (http_status < 200 || http_status >= 300) {
        resp.status = OPENAI_STATUS_API_ERROR;
        char msg[192];
        if (out_of_quota && cfg->use_anthropic) {
            snprintf(msg, sizeof(msg),
                     "HTTP status 429 (enforced_spend_limit_reached) from Anthropic Messages API: the "
                     "organization reached its monthly spend limit; not retried");
        } else if (out_of_quota) {
            snprintf(msg, sizeof(msg),
                     "HTTP status 429 (insufficient_quota) from OpenAI Responses API: the account is out of "
                     "credit; not retried");
        } else {
            snprintf(msg, sizeof(msg), "HTTP status %ld from %s", http_status, api_name);
        }
        resp.error_message = xstrdup(msg);
        return resp;
    }

    cJSON *root = cJSON_Parse(resp.raw_response_json);
    if (root == NULL) {
        resp.status = OPENAI_STATUS_JSON_PARSE_ERROR;
        resp.error_message = xstrdup("response body is not valid JSON");
        return resp;
    }

    int is_refusal = 0;
    int is_truncated = 0;
    int envelope_ok = cfg->use_anthropic ? anthropic_extract_envelope(root, &resp, &is_refusal, &is_truncated)
                                         : extract_envelope(root, &resp, &is_refusal, &is_truncated);
    if (!envelope_ok) {
        cJSON_Delete(root);
        resp.status = OPENAI_STATUS_JSON_PARSE_ERROR;
        char msg[128];
        snprintf(msg, sizeof(msg), "response JSON does not have the expected %s shape", api_name);
        free(resp.error_message);
        resp.error_message = xstrdup(msg);
        return resp;
    }
    cJSON_Delete(root);

    /* Real tokens were consumed regardless of what happens next (refusal,
     * truncation, and parse failure all still cost money), so the budget
     * must be charged here. */
    /* One set of rates (budget_cfg) for both the gate's running total and
     * the cost written to the experiment log. */
    budget_record_usage(budget_cfg, budget_state, resp.input_tokens, resp.output_tokens);
    resp.cost_usd = budget_compute_cost_usd(budget_cfg, resp.input_tokens, resp.output_tokens);

    if (is_refusal) {
        resp.status = OPENAI_STATUS_REFUSAL;
        if (resp.error_message == NULL) {
            resp.error_message = xstrdup("model refused to produce a decision");
        }
        return resp;
    }

    if (is_truncated) {
        resp.status = OPENAI_STATUS_TRUNCATED;
        if (resp.error_message == NULL) { /* the Claude reader names the stop reason itself */
            resp.error_message = xstrdup("model output was truncated before completion");
        }
        return resp;
    }

    if (!parse_decision_json(&resp)) {
        resp.status = OPENAI_STATUS_JSON_PARSE_ERROR;
        /* parse_decision_json() already set resp.error_message */
        return resp;
    }

    resp.decision_parsed = 1;
    resp.status = OPENAI_STATUS_OK;
    return resp;
}
