/*
 * test_budget.c
 *
 * Pure-logic unit tests for budget.{h,c}. No dependency on
 * libcurl/cJSON/SQLite.
 *
 * Covers (per project spec):
 *   - cost formula: input $1.00/1M tokens, output $5.00/1M tokens by default
 *   - token prices from INPUT_/OUTPUT_USD_PER_MILLION_TOKENS: unset or
 *     empty gives the defaults, a valid value is used by both the cost
 *     function and the recorded running total, zero is allowed, and a
 *     value that is not a complete finite number >= 0 is rejected (named
 *     in bad_rate_variable, and the gate then refuses every request)
 *   - stopping immediately once MAX_TOTAL_COST_USD is exceeded
 *   - stopping once MAX_REQUESTS is reached
 *   - stopping once MAX_CONCURRENT_REQUESTS is reached
 *   - STOP_ON_BUDGET_EXCEEDED=0 opt-out behavior
 */
/* setenv/unsetenv are POSIX, not strict C17. */
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "budget.h"

/* The default prices, for configs built by hand in the tests below. */
#define DEFAULT_RATES                                                   \
    .input_usd_per_million_tokens = BUDGET_INPUT_USD_PER_MILLION_TOKENS, \
    .output_usd_per_million_tokens = BUDGET_OUTPUT_USD_PER_MILLION_TOKENS

static int near(double a, double b) { return a - b < 1e-9 && b - a < 1e-9; }

static void test_cost_formula(void) {
    budget_config_t cfg = {DEFAULT_RATES};
    double c = budget_compute_cost_usd(&cfg, 1000000, 0);
    assert(c > 0.999 && c < 1.001); /* $1.00 for 1M input tokens */

    c = budget_compute_cost_usd(&cfg, 0, 1000000);
    assert(c > 4.999 && c < 5.001); /* $5.00 for 1M output tokens */

    c = budget_compute_cost_usd(&cfg, 1000000, 1000000);
    assert(c > 5.999 && c < 6.001); /* $6.00 combined */

    c = budget_compute_cost_usd(&cfg, 0, 0);
    assert(c == 0.0);
}

static void clear_rate_env(void) {
    unsetenv("INPUT_USD_PER_MILLION_TOKENS");
    unsetenv("OUTPUT_USD_PER_MILLION_TOKENS");
}

static void test_default_rates_when_unset_or_empty(void) {
    clear_rate_env();
    budget_config_t cfg = budget_config_from_env();
    assert(cfg.bad_rate_variable == NULL);
    assert(cfg.input_usd_per_million_tokens == 1.00);
    assert(cfg.output_usd_per_million_tokens == 5.00);
    assert(near(budget_compute_cost_usd(&cfg, 1000000, 1000000), 6.00));

    setenv("INPUT_USD_PER_MILLION_TOKENS", "", 1);
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "", 1);
    cfg = budget_config_from_env();
    assert(cfg.bad_rate_variable == NULL);
    assert(cfg.input_usd_per_million_tokens == 1.00);
    assert(cfg.output_usd_per_million_tokens == 5.00);
    clear_rate_env();
}

static void test_rates_from_env_used_by_cost_and_running_total(void) {
    setenv("INPUT_USD_PER_MILLION_TOKENS", "0.10", 1);
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "0.50", 1);
    budget_config_t cfg = budget_config_from_env();
    assert(cfg.bad_rate_variable == NULL);
    assert(near(cfg.input_usd_per_million_tokens, 0.10));
    assert(near(cfg.output_usd_per_million_tokens, 0.50));
    assert(near(budget_compute_cost_usd(&cfg, 1000000, 0), 0.10));
    assert(near(budget_compute_cost_usd(&cfg, 0, 1000000), 0.50));

    budget_state_t st;
    budget_state_init(&st);
    budget_record_usage(&cfg, &st, 2000000, 1000000);
    assert(near(st.total_cost_usd, 0.70)); /* 2 x 0.10 + 1 x 0.50 */
    assert(budget_can_send(&cfg, &st) == 1);

    /* Only one of the two set: the other keeps its default. */
    clear_rate_env();
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "2.5e0", 1);
    cfg = budget_config_from_env();
    assert(cfg.bad_rate_variable == NULL);
    assert(cfg.input_usd_per_million_tokens == 1.00);
    assert(near(cfg.output_usd_per_million_tokens, 2.5));
    clear_rate_env();
}

static void test_zero_rate_accepted(void) {
    setenv("INPUT_USD_PER_MILLION_TOKENS", "0", 1);
    setenv("OUTPUT_USD_PER_MILLION_TOKENS", "0.0", 1);
    budget_config_t cfg = budget_config_from_env();
    assert(cfg.bad_rate_variable == NULL);
    assert(cfg.input_usd_per_million_tokens == 0.0 && cfg.output_usd_per_million_tokens == 0.0);
    assert(budget_compute_cost_usd(&cfg, 1000000, 1000000) == 0.0);
    budget_state_t st;
    budget_state_init(&st);
    assert(budget_can_send(&cfg, &st) == 1);
    clear_rate_env();
}

static void test_bad_rates_rejected(void) {
    static const char *const bad[] = {"abc", "0.10x", "1,5", "0.5 ", " ", "-0.1", "-1",
                                      "inf", "-inf", "nan", "1e999"};
    budget_state_t st;
    budget_state_init(&st);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        clear_rate_env();
        setenv("INPUT_USD_PER_MILLION_TOKENS", bad[i], 1);
        budget_config_t cfg = budget_config_from_env();
        if (cfg.bad_rate_variable == NULL) fprintf(stderr, "accepted bad input rate '%s'\n", bad[i]);
        assert(cfg.bad_rate_variable != NULL && strcmp(cfg.bad_rate_variable, "INPUT_USD_PER_MILLION_TOKENS") == 0);
        assert(budget_can_send(&cfg, &st) == 0); /* fail closed: no price, no request */

        clear_rate_env();
        setenv("INPUT_USD_PER_MILLION_TOKENS", "0.10", 1);
        setenv("OUTPUT_USD_PER_MILLION_TOKENS", bad[i], 1);
        cfg = budget_config_from_env();
        if (cfg.bad_rate_variable == NULL) fprintf(stderr, "accepted bad output rate '%s'\n", bad[i]);
        assert(cfg.bad_rate_variable != NULL &&
               strcmp(cfg.bad_rate_variable, "OUTPUT_USD_PER_MILLION_TOKENS") == 0);
        assert(budget_can_send(&cfg, &st) == 0);
    }
    clear_rate_env();
}

static void test_cost_ceiling_stops_before_next_request(void) {
    budget_config_t cfg = {.max_total_cost_usd = 1.00,
                             .max_requests = 100,
                             .max_concurrent_requests = 5,
                             .stop_on_budget_exceeded = 1,
                             DEFAULT_RATES};
    budget_state_t st;
    budget_state_init(&st);

    assert(budget_can_send(&cfg, &st) == 1);

    /* Exactly at the ceiling: not yet "exceeded" (strict >), still allowed. */
    budget_record_usage(&cfg, &st, 1000000, 0); /* costs exactly $1.00 */
    assert(budget_cost_exceeded(&cfg, &st) == 0);
    assert(budget_can_send(&cfg, &st) == 1);

    /* One more token pushes strictly over budget: must now refuse. */
    budget_record_usage(&cfg, &st, 1, 0);
    assert(budget_cost_exceeded(&cfg, &st) == 1);
    assert(budget_can_send(&cfg, &st) == 0);
}

static void test_request_count_limit(void) {
    budget_config_t cfg = {.max_total_cost_usd = 1000.0,
                             .max_requests = 2,
                             .max_concurrent_requests = 5,
                             .stop_on_budget_exceeded = 1,
                             DEFAULT_RATES};
    budget_state_t st;
    budget_state_init(&st);

    assert(budget_can_send(&cfg, &st) == 1);
    budget_record_usage(&cfg, &st, 10, 10);
    assert(budget_can_send(&cfg, &st) == 1); /* request_count == 1 < 2 */
    budget_record_usage(&cfg, &st, 10, 10);
    assert(budget_request_count_exceeded(&cfg, &st) == 1); /* request_count == 2 >= 2 */
    assert(budget_can_send(&cfg, &st) == 0);
}

static void test_concurrency_limit(void) {
    budget_config_t cfg = {.max_total_cost_usd = 1000.0,
                             .max_requests = 1000,
                             .max_concurrent_requests = 1,
                             .stop_on_budget_exceeded = 1,
                             DEFAULT_RATES};
    budget_state_t st;
    budget_state_init(&st);

    assert(budget_can_send(&cfg, &st) == 1);
    budget_enter_flight(&st);
    assert(budget_concurrency_exceeded(&cfg, &st) == 1);
    assert(budget_can_send(&cfg, &st) == 0);
    budget_leave_flight(&st);
    assert(budget_can_send(&cfg, &st) == 1);
}

static void test_stop_on_budget_exceeded_opt_out(void) {
    budget_config_t cfg = {.max_total_cost_usd = 0.0001,
                             .max_requests = 1000,
                             .max_concurrent_requests = 5,
                             .stop_on_budget_exceeded = 0,
                             DEFAULT_RATES};
    budget_state_t st;
    budget_state_init(&st);

    budget_record_usage(&cfg, &st, 1000000, 1000000); /* way over the tiny ceiling */
    assert(budget_cost_exceeded(&cfg, &st) == 1);
    /* With the opt-out set, cost overrun no longer blocks new sends, but
     * request-count/concurrency gates still would if triggered. */
    assert(budget_can_send(&cfg, &st) == 1);
}

static void test_request_count_never_mutated_by_budget_check(void) {
    /* budget_can_send() must be a pure read -- it must never itself
     * record a request or cost, otherwise merely checking the gate would
     * consume budget. */
    budget_config_t cfg = {.max_total_cost_usd = 1.0,
                             .max_requests = 5,
                             .max_concurrent_requests = 5,
                             .stop_on_budget_exceeded = 1,
                             DEFAULT_RATES};
    budget_state_t st;
    budget_state_init(&st);
    for (int i = 0; i < 10; i++) {
        budget_can_send(&cfg, &st);
    }
    assert(st.request_count == 0);
    assert(st.total_cost_usd == 0.0);
}

int main(void) {
    test_cost_formula();
    test_default_rates_when_unset_or_empty();
    test_rates_from_env_used_by_cost_and_running_total();
    test_zero_rate_accepted();
    test_bad_rates_rejected();
    test_cost_ceiling_stops_before_next_request();
    test_request_count_limit();
    test_concurrency_limit();
    test_stop_on_budget_exceeded_opt_out();
    test_request_count_never_mutated_by_budget_check();
    printf("test_budget: ALL TESTS PASSED\n");
    return 0;
}
