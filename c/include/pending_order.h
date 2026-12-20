/*
 * pending_order.h
 *
 * The "ready to send to the bank" order list. This project deliberately
 * does NOT call the bank/broker process directly from here -- the bank is a
 * separate program (bank_server) reached over HTTP. This header defines a
 * clean struct boundary plus a function-pointer hook so a future HTTP
 * client can be wired in without agent_runner needing to know about it.
 *
 * Pure C, no external dependency, depends only on decision_validate.h
 * (also dependency-free) so it is unit-testable without
 * libcurl/cJSON/SQLite.
 */
#ifndef AI_TRADING_PENDING_ORDER_H
#define AI_TRADING_PENDING_ORDER_H

#include <stddef.h>

#include "decision_validate.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char market[DECISION_MARKET_FIELD_SIZE];
    char ticker[DECISION_TICKER_FIELD_SIZE];
    decision_action_t action;
    long shares;
    char *reason; /* heap-allocated, owned by this struct */
} pending_order_t;

typedef struct {
    pending_order_t *orders;
    size_t count;
} pending_order_list_t;

/* Hook for the (not-yet-written) HTTP client that will submit orders to
 * bank_server. agent_runner never calls the bank directly; it only invokes
 * this callback if the caller supplied one. Passing NULL is valid and
 * means "just produce the data structure, don't submit anything". */
typedef void (*bank_submit_fn_t)(const pending_order_list_t *orders, void *user_data);

void pending_order_list_init(pending_order_list_t *list);

/* Deep-copies every order out of `decision` (which must already have
 * passed decision_validate_result() -- this function does not re-validate)
 * into a freshly allocated pending_order_list_t. A HOLD decision (zero
 * orders) produces an empty, valid, zero-count list -- that is not an
 * error. Returns 0 on success, -1 on allocation failure (list left
 * zeroed/empty on failure). */
int pending_order_list_from_decision(pending_order_list_t *out, const decision_result_t *decision);

void pending_order_list_free(pending_order_list_t *list);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_PENDING_ORDER_H */
