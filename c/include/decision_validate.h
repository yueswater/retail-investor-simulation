/*
 * decision_validate.h
 *
 * Pure-C (no libcurl / cJSON / SQLite dependency) representation and
 * validation of the trading-decision JSON produced by the model. This is
 * layer 1 of validation only: "does this JSON look like a well-formed
 * decision" (action enum, positive integer shares, reason length counted in
 * UTF-8 codepoints). It intentionally knows nothing about whether a bank
 * would actually accept the order -- that is the broker/order module's job.
 *
 * Every function in this header is implemented in decision_validate.c with
 * no includes beyond the standard library, so it can be compiled and unit
 * tested even on a machine that is missing libcurl-dev / libcjson-dev /
 * libsqlite3-dev.
 */
#ifndef AI_TRADING_DECISION_VALIDATE_H
#define AI_TRADING_DECISION_VALIDATE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum number of UTF-8 codepoints allowed in a single `reason` or
 * `hold_reason` string, per the research protocol. */
#define DECISION_REASON_MAX_CODEPOINTS 250

/* Fixed-size fields are generous upper bounds for Taiwan market/ticker
 * codes (e.g. market="TWSE"/"TPEX", ticker="2330"). */
#define DECISION_MARKET_FIELD_SIZE 16
#define DECISION_TICKER_FIELD_SIZE 32

typedef enum {
    DECISION_ACTION_BUY = 0,
    DECISION_ACTION_SELL = 1
} decision_action_t;

typedef struct {
    char market[DECISION_MARKET_FIELD_SIZE];
    char ticker[DECISION_TICKER_FIELD_SIZE];
    decision_action_t action;
    long shares;      /* must be a strictly positive integer */
    char *reason;      /* heap-allocated NUL-terminated UTF-8, owned by this struct */
} decision_order_t;

typedef struct {
    decision_order_t *orders;
    size_t order_count;
    size_t order_capacity;
    char *hold_reason;  /* heap-allocated NUL-terminated UTF-8, owned by this struct, may be "" */
} decision_result_t;

/* ---- lifecycle ---------------------------------------------------------- */

void decision_result_init(decision_result_t *result);

/* Deep-copies market/ticker/reason. Returns 0 on success, -1 on allocation
 * failure (result left unmodified on failure, aside from possible growth of
 * internal capacity which is harmless). */
int decision_result_add_order(decision_result_t *result,
                               const char *market,
                               const char *ticker,
                               decision_action_t action,
                               long shares,
                               const char *reason);

/* Deep-copies hold_reason. Returns 0 on success, -1 on allocation failure. */
int decision_result_set_hold_reason(decision_result_t *result, const char *hold_reason);

/* Convenience constructor for an explicit HOLD decision (no orders). Used by
 * the DRY_RUN path in openai_client so the fixed fake response is built from
 * the same code path that real HOLD decisions use. Returns 0 on success, -1
 * on allocation failure. */
int decision_result_init_hold(decision_result_t *result, const char *hold_reason);

void decision_result_free(decision_result_t *result);

/* ---- UTF-8 helpers -------------------------------------------------------
 *
 * Counts Unicode codepoints, NOT bytes. A single Traditional Chinese
 * character is almost always a 3-byte UTF-8 sequence but must count as 1
 * character, so `strlen()` must never be used to enforce the 250-character
 * limit in this project.
 */

/* Counts the number of UTF-8 codepoints in a NUL-terminated string. Robust
 * against malformed input: continuation bytes (0b10xxxxxx) are not counted
 * as separate codepoints, so even a truncated/garbled UTF-8 string yields a
 * sane (non-exploding) count rather than crashing or looping forever. */
size_t utf8_count_codepoints(const char *s);

/* ---- action enum helpers -------------------------------------------------- */

/* Case-sensitive, matches exactly "BUY" or "SELL" (the schema only allows
 * those two literal strings). Returns 1 and writes *out on success, 0 on
 * failure (leaves *out unmodified). */
int decision_action_from_string(const char *s, decision_action_t *out);

const char *decision_action_to_string(decision_action_t action);

/* ---- schema-level validation ---------------------------------------------- */

typedef enum {
    DECISION_VALID_OK = 0,
    DECISION_VALID_ERR_MARKET_EMPTY,
    DECISION_VALID_ERR_TICKER_EMPTY,
    DECISION_VALID_ERR_ACTION_INVALID,
    DECISION_VALID_ERR_SHARES_NONPOSITIVE,
    DECISION_VALID_ERR_SHARES_NOT_INTEGER,
    DECISION_VALID_ERR_REASON_NULL,
    DECISION_VALID_ERR_REASON_TOO_LONG,
    DECISION_VALID_ERR_HOLD_REASON_TOO_LONG
} decision_validation_error_t;

const char *decision_validation_error_string(decision_validation_error_t err);

/* Validates a single order against the schema rules (not bank rules):
 *   - market, ticker non-empty
 *   - action is BUY or SELL (enforced by the type system already, but the
 *     string-origin case is checked by decision_action_from_string upstream)
 *   - shares > 0
 *   - reason non-NULL and <= 250 UTF-8 codepoints
 */
decision_validation_error_t decision_validate_order(const decision_order_t *order);

/* Validates every order in `result`, plus hold_reason length. On the first
 * failing order, writes its index to *bad_order_index_out (if non-NULL) and
 * returns the corresponding error. Returns DECISION_VALID_OK if everything
 * passes (including the HOLD case where order_count == 0). */
decision_validation_error_t decision_validate_result(const decision_result_t *result,
                                                       size_t *bad_order_index_out);

/* Used when parsing a JSON number (which arrives as a double from cJSON)
 * into the `shares` field: verifies it is an exact positive integer (no
 * fractional part, no NaN/Inf, fits in a long) before narrowing it. Returns
 * 1 and writes *out_shares on success, 0 on failure. Pure math, no JSON
 * library needed, which is why it lives here rather than in openai_client. */
int decision_validate_shares_number(double raw_number, long *out_shares);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_DECISION_VALIDATE_H */
