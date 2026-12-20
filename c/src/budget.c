/*
 * budget.c
 *
 * Pure-C, no dependency beyond the standard library, so it can be unit
 * tested without libcurl/cJSON/SQLite installed.
 */
#include "budget.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void budget_state_init(budget_state_t *state) {
    state->total_cost_usd = 0.0;
    state->request_count = 0;
    state->in_flight_count = 0;
}

static int env_bool_default_true(const char *name) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        return 1;
    }
    if (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 || strcmp(v, "False") == 0 ||
        strcmp(v, "FALSE") == 0) {
        return 0;
    }
    return 1;
}

static double env_double_default(const char *name, double fallback) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        return fallback;
    }
    char *end = NULL;
    double parsed = strtod(v, &end);
    if (end == v) {
        return fallback; /* unparseable, fall back conservatively */
    }
    return parsed;
}

static long env_long_default(const char *name, long fallback) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        return fallback;
    }
    char *end = NULL;
    long parsed = strtol(v, &end, 10);
    if (end == v) {
        return fallback;
    }
    return parsed;
}

/* Reads one token price. Unset or empty: fallback. Otherwise the whole
 * string must be a finite number >= 0, or 0 is returned and *out is left
 * alone; a typo must never quietly select a price. */
static int env_rate(const char *name, double fallback, double *out) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') {
        *out = fallback;
        return 1;
    }
    char *end = NULL;
    double parsed = strtod(v, &end);
    if (end == v || *end != '\0' || !isfinite(parsed) || parsed < 0.0) {
        return 0;
    }
    *out = parsed;
    return 1;
}

budget_config_t budget_config_from_env(void) {
    budget_config_t cfg;
    /* Conservative defaults: small budget, few requests, serialized, and
     * stop-on-exceed ON. A missing/malformed env var must never silently
     * grant unlimited spend. */
    cfg.max_total_cost_usd = env_double_default("MAX_TOTAL_COST_USD", 1.00);
    cfg.max_requests = env_long_default("MAX_REQUESTS", 10);
    cfg.max_concurrent_requests = (int)env_long_default("MAX_CONCURRENT_REQUESTS", 1);
    if (cfg.max_concurrent_requests < 1) {
        cfg.max_concurrent_requests = 1;
    }
    cfg.stop_on_budget_exceeded = env_bool_default_true("STOP_ON_BUDGET_EXCEEDED");

    /* Defaults first, so a rejected variable still leaves a defined value;
     * bad_rate_variable closes the gate in that case anyway. */
    cfg.input_usd_per_million_tokens = BUDGET_INPUT_USD_PER_MILLION_TOKENS;
    cfg.output_usd_per_million_tokens = BUDGET_OUTPUT_USD_PER_MILLION_TOKENS;
    cfg.bad_rate_variable = NULL;
    if (!env_rate("INPUT_USD_PER_MILLION_TOKENS", BUDGET_INPUT_USD_PER_MILLION_TOKENS,
                  &cfg.input_usd_per_million_tokens)) {
        cfg.bad_rate_variable = "INPUT_USD_PER_MILLION_TOKENS";
    } else if (!env_rate("OUTPUT_USD_PER_MILLION_TOKENS", BUDGET_OUTPUT_USD_PER_MILLION_TOKENS,
                         &cfg.output_usd_per_million_tokens)) {
        cfg.bad_rate_variable = "OUTPUT_USD_PER_MILLION_TOKENS";
    }
    return cfg;
}

double budget_compute_cost_usd(const budget_config_t *cfg, long input_tokens, long output_tokens) {
    double input_cost = ((double)input_tokens / 1000000.0) * cfg->input_usd_per_million_tokens;
    double output_cost = ((double)output_tokens / 1000000.0) * cfg->output_usd_per_million_tokens;
    return input_cost + output_cost;
}

int budget_cost_exceeded(const budget_config_t *cfg, const budget_state_t *state) {
    return state->total_cost_usd > cfg->max_total_cost_usd;
}

int budget_request_count_exceeded(const budget_config_t *cfg, const budget_state_t *state) {
    return state->request_count >= cfg->max_requests;
}

int budget_concurrency_exceeded(const budget_config_t *cfg, const budget_state_t *state) {
    return state->in_flight_count >= cfg->max_concurrent_requests;
}

int budget_can_send(const budget_config_t *cfg, const budget_state_t *state) {
    if (cfg->bad_rate_variable != NULL) {
        return 0; /* the price is unknown, so no cost could be tracked */
    }
    if (budget_request_count_exceeded(cfg, state)) {
        return 0;
    }
    if (budget_concurrency_exceeded(cfg, state)) {
        return 0;
    }
    if (cfg->stop_on_budget_exceeded && budget_cost_exceeded(cfg, state)) {
        return 0;
    }
    return 1;
}

void budget_record_usage(const budget_config_t *cfg, budget_state_t *state, long input_tokens,
                         long output_tokens) {
    state->total_cost_usd += budget_compute_cost_usd(cfg, input_tokens, output_tokens);
    state->request_count += 1;
}

void budget_enter_flight(budget_state_t *state) { state->in_flight_count += 1; }

void budget_leave_flight(budget_state_t *state) {
    if (state->in_flight_count > 0) {
        state->in_flight_count -= 1;
    }
}
