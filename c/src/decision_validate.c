/*
 * decision_validate.c
 *
 * Deliberately depends on nothing but the C standard library so it can be
 * compiled and unit tested in isolation, even without libcurl/cJSON/SQLite
 * development headers installed.
 */
#include "decision_validate.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DECISION_ORDER_INITIAL_CAPACITY 4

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

static void copy_fixed_field(char *dst, size_t dst_size, const char *src) {
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void decision_result_init(decision_result_t *result) {
    result->orders = NULL;
    result->order_count = 0;
    result->order_capacity = 0;
    result->hold_reason = NULL;
}

static int decision_result_grow(decision_result_t *result) {
    size_t new_capacity = result->order_capacity == 0
                               ? DECISION_ORDER_INITIAL_CAPACITY
                               : result->order_capacity * 2;
    decision_order_t *grown =
        (decision_order_t *)realloc(result->orders, new_capacity * sizeof(decision_order_t));
    if (grown == NULL) {
        return -1;
    }
    result->orders = grown;
    result->order_capacity = new_capacity;
    return 0;
}

int decision_result_add_order(decision_result_t *result,
                               const char *market,
                               const char *ticker,
                               decision_action_t action,
                               long shares,
                               const char *reason) {
    if (result->order_count >= result->order_capacity) {
        if (decision_result_grow(result) != 0) {
            return -1;
        }
    }

    char *reason_copy = xstrdup(reason != NULL ? reason : "");
    if (reason_copy == NULL) {
        return -1;
    }

    decision_order_t *slot = &result->orders[result->order_count];
    copy_fixed_field(slot->market, DECISION_MARKET_FIELD_SIZE, market);
    copy_fixed_field(slot->ticker, DECISION_TICKER_FIELD_SIZE, ticker);
    slot->action = action;
    slot->shares = shares;
    slot->reason = reason_copy;

    result->order_count += 1;
    return 0;
}

int decision_result_set_hold_reason(decision_result_t *result, const char *hold_reason) {
    char *copy = xstrdup(hold_reason != NULL ? hold_reason : "");
    if (copy == NULL) {
        return -1;
    }
    free(result->hold_reason);
    result->hold_reason = copy;
    return 0;
}

int decision_result_init_hold(decision_result_t *result, const char *hold_reason) {
    decision_result_init(result);
    return decision_result_set_hold_reason(result, hold_reason);
}

void decision_result_free(decision_result_t *result) {
    if (result == NULL) {
        return;
    }
    for (size_t i = 0; i < result->order_count; i++) {
        free(result->orders[i].reason);
    }
    free(result->orders);
    free(result->hold_reason);
    result->orders = NULL;
    result->order_count = 0;
    result->order_capacity = 0;
    result->hold_reason = NULL;
}

size_t utf8_count_codepoints(const char *s) {
    if (s == NULL) {
        return 0;
    }
    size_t count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p != '\0') {
        /* Any byte that is NOT a UTF-8 continuation byte (10xxxxxx) starts a
         * new codepoint. This is correct for well-formed UTF-8 and degrades
         * gracefully (never over/under-flows, never loops) on malformed
         * input, which matters because this count gates a hard business
         * rule and must not be fooled by byte-length tricks. */
        if ((*p & 0xC0u) != 0x80u) {
            count++;
        }
        p++;
    }
    return count;
}

int decision_action_from_string(const char *s, decision_action_t *out) {
    if (s == NULL) {
        return 0;
    }
    if (strcmp(s, "BUY") == 0) {
        *out = DECISION_ACTION_BUY;
        return 1;
    }
    if (strcmp(s, "SELL") == 0) {
        *out = DECISION_ACTION_SELL;
        return 1;
    }
    return 0;
}

const char *decision_action_to_string(decision_action_t action) {
    switch (action) {
        case DECISION_ACTION_BUY:
            return "BUY";
        case DECISION_ACTION_SELL:
            return "SELL";
        default:
            return "UNKNOWN";
    }
}

const char *decision_validation_error_string(decision_validation_error_t err) {
    switch (err) {
        case DECISION_VALID_OK:
            return "OK";
        case DECISION_VALID_ERR_MARKET_EMPTY:
            return "market field is empty";
        case DECISION_VALID_ERR_TICKER_EMPTY:
            return "ticker field is empty";
        case DECISION_VALID_ERR_ACTION_INVALID:
            return "action must be BUY or SELL";
        case DECISION_VALID_ERR_SHARES_NONPOSITIVE:
            return "shares must be a positive integer";
        case DECISION_VALID_ERR_SHARES_NOT_INTEGER:
            return "shares must be an integer (no fractional part)";
        case DECISION_VALID_ERR_REASON_NULL:
            return "reason must not be null";
        case DECISION_VALID_ERR_REASON_TOO_LONG:
            return "reason exceeds 250 UTF-8 characters";
        case DECISION_VALID_ERR_HOLD_REASON_TOO_LONG:
            return "hold_reason exceeds 250 UTF-8 characters";
        default:
            return "unknown validation error";
    }
}

decision_validation_error_t decision_validate_order(const decision_order_t *order) {
    if (order->market[0] == '\0') {
        return DECISION_VALID_ERR_MARKET_EMPTY;
    }
    if (order->ticker[0] == '\0') {
        return DECISION_VALID_ERR_TICKER_EMPTY;
    }
    if (order->action != DECISION_ACTION_BUY && order->action != DECISION_ACTION_SELL) {
        return DECISION_VALID_ERR_ACTION_INVALID;
    }
    if (order->shares <= 0) {
        return DECISION_VALID_ERR_SHARES_NONPOSITIVE;
    }
    if (order->reason == NULL) {
        return DECISION_VALID_ERR_REASON_NULL;
    }
    if (utf8_count_codepoints(order->reason) > DECISION_REASON_MAX_CODEPOINTS) {
        return DECISION_VALID_ERR_REASON_TOO_LONG;
    }
    return DECISION_VALID_OK;
}

decision_validation_error_t decision_validate_result(const decision_result_t *result,
                                                       size_t *bad_order_index_out) {
    for (size_t i = 0; i < result->order_count; i++) {
        decision_validation_error_t err = decision_validate_order(&result->orders[i]);
        if (err != DECISION_VALID_OK) {
            if (bad_order_index_out != NULL) {
                *bad_order_index_out = i;
            }
            return err;
        }
    }
    if (result->hold_reason != NULL &&
        utf8_count_codepoints(result->hold_reason) > DECISION_REASON_MAX_CODEPOINTS) {
        return DECISION_VALID_ERR_HOLD_REASON_TOO_LONG;
    }
    return DECISION_VALID_OK;
}

int decision_validate_shares_number(double raw_number, long *out_shares) {
    if (isnan(raw_number) || isinf(raw_number)) {
        return 0;
    }
    if (raw_number <= 0.0) {
        return 0;
    }
    double rounded = floor(raw_number);
    if (rounded != raw_number) {
        return 0; /* has a fractional part: not an integer */
    }
    if (rounded > (double)LONG_MAX) {
        return 0;
    }
    *out_shares = (long)rounded;
    return 1;
}
