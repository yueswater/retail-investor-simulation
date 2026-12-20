/*
 * budget.h
 *
 * Pure-C budget/cost accounting and stop-the-world gating logic, with no
 * dependency on libcurl / cJSON / SQLite. openai_client consults
 * budget_can_send() BEFORE making any network call, and calls
 * budget_record_usage() AFTER a successful call using the real token usage
 * reported by the API. Nothing in this module ever actually sends a
 * request -- it only answers "is it allowed right now".
 *
 * Pricing: per million tokens, read from INPUT_USD_PER_MILLION_TOKENS and
 * OUTPUT_USD_PER_MILLION_TOKENS by budget_config_from_env(). Unset or
 * empty means the defaults below, the prices of gpt-6.1-terra:
 *   input:  US$1.00 / 1,000,000 tokens
 *   output: US$5.00 / 1,000,000 tokens
 * The same two rates drive the budget gate and the cost written to the
 * experiment log, so they can never disagree.
 */
#ifndef AI_TRADING_BUDGET_H
#define AI_TRADING_BUDGET_H

#ifdef __cplusplus
extern "C" {
#endif

#define BUDGET_INPUT_USD_PER_MILLION_TOKENS 1.00
#define BUDGET_OUTPUT_USD_PER_MILLION_TOKENS 5.00

typedef struct {
    double max_total_cost_usd;     /* MAX_TOTAL_COST_USD */
    long max_requests;              /* MAX_REQUESTS */
    int max_concurrent_requests;     /* MAX_CONCURRENT_REQUESTS */
    int stop_on_budget_exceeded;      /* STOP_ON_BUDGET_EXCEEDED: 1 or 0 */
    double input_usd_per_million_tokens;  /* INPUT_USD_PER_MILLION_TOKENS */
    double output_usd_per_million_tokens; /* OUTPUT_USD_PER_MILLION_TOKENS */
    /* NULL when both rates are valid. Otherwise the name of the first rate
     * variable whose value is not a finite number >= 0; budget_can_send()
     * then refuses every request, and a runner must refuse to start. */
    const char *bad_rate_variable;
} budget_config_t;

typedef struct {
    double total_cost_usd;
    long request_count;
    int in_flight_count;
} budget_state_t;

void budget_state_init(budget_state_t *state);

/* Reads MAX_TOTAL_COST_USD, MAX_REQUESTS, MAX_CONCURRENT_REQUESTS,
 * STOP_ON_BUDGET_EXCEEDED from the environment, with conservative defaults
 * if a variable is unset or unparseable (defaults favor stopping early,
 * never favor spending more).
 *
 * Also reads INPUT_USD_PER_MILLION_TOKENS and OUTPUT_USD_PER_MILLION_TOKENS.
 * Unset or empty gives the BUDGET_*_USD_PER_MILLION_TOKENS defaults. Any
 * other value must parse completely as a finite number >= 0 (zero is
 * allowed); if it does not, bad_rate_variable names the variable instead
 * of a price being guessed. */
budget_config_t budget_config_from_env(void);

/* Cost of a single call given actual token usage from the API response,
 * at the rates in cfg. */
double budget_compute_cost_usd(const budget_config_t *cfg, long input_tokens, long output_tokens);

/* True if total_cost_usd has already gone past the configured ceiling. */
int budget_cost_exceeded(const budget_config_t *cfg, const budget_state_t *state);

/* True if request_count has already reached/passed MAX_REQUESTS. */
int budget_request_count_exceeded(const budget_config_t *cfg, const budget_state_t *state);

/* True if in_flight_count has already reached MAX_CONCURRENT_REQUESTS. */
int budget_concurrency_exceeded(const budget_config_t *cfg, const budget_state_t *state);

/* The single gate every caller must check immediately before issuing a new
 * network request. Returns 1 if a new request may be sent right now, 0 if
 * it must NOT be sent (budget/request-count/concurrency exceeded). When
 * stop_on_budget_exceeded is false, cost overrun no longer blocks new
 * requests (but request_count/concurrency limits still do) -- this exists
 * only to allow an explicit opt-out for debugging and defaults to blocking.
 * A config with bad_rate_variable set never allows a request. */
int budget_can_send(const budget_config_t *cfg, const budget_state_t *state);

/* Updates running totals after a completed call. Must be called exactly
 * once per completed call that consumed real tokens (never for DRY_RUN,
 * never for calls that failed before the API returned usage). */
void budget_record_usage(const budget_config_t *cfg, budget_state_t *state, long input_tokens,
                         long output_tokens);

void budget_enter_flight(budget_state_t *state);
void budget_leave_flight(budget_state_t *state);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_BUDGET_H */
