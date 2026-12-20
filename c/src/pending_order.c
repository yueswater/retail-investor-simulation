/*
 * pending_order.c
 *
 * Pure C, depends only on the standard library and decision_validate.h.
 */
#include "pending_order.h"

#include <stdlib.h>
#include <string.h>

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

void pending_order_list_init(pending_order_list_t *list) {
    list->orders = NULL;
    list->count = 0;
}

int pending_order_list_from_decision(pending_order_list_t *out, const decision_result_t *decision) {
    pending_order_list_init(out);
    if (decision->order_count == 0) {
        return 0; /* HOLD: empty list is the correct, valid result */
    }

    pending_order_t *orders =
        (pending_order_t *)calloc(decision->order_count, sizeof(pending_order_t));
    if (orders == NULL) {
        return -1;
    }

    for (size_t i = 0; i < decision->order_count; i++) {
        const decision_order_t *src = &decision->orders[i];
        pending_order_t *dst = &orders[i];
        memcpy(dst->market, src->market, DECISION_MARKET_FIELD_SIZE);
        memcpy(dst->ticker, src->ticker, DECISION_TICKER_FIELD_SIZE);
        dst->action = src->action;
        dst->shares = src->shares;
        dst->reason = xstrdup(src->reason != NULL ? src->reason : "");
        if (dst->reason == NULL) {
            /* roll back everything allocated so far */
            for (size_t j = 0; j <= i; j++) {
                free(orders[j].reason);
            }
            free(orders);
            pending_order_list_init(out);
            return -1;
        }
    }

    out->orders = orders;
    out->count = decision->order_count;
    return 0;
}

void pending_order_list_free(pending_order_list_t *list) {
    if (list == NULL) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        free(list->orders[i].reason);
    }
    free(list->orders);
    list->orders = NULL;
    list->count = 0;
}
