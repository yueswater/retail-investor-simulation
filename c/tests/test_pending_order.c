/*
 * test_pending_order.c
 *
 * Pure-logic unit tests for pending_order.{h,c} (depends only on
 * decision_validate.{h,c}, no libcurl/cJSON/SQLite).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "decision_validate.h"
#include "pending_order.h"

static void test_hold_produces_empty_list(void) {
    decision_result_t hold;
    decision_result_init_hold(&hold, "nothing stands out today");

    pending_order_list_t pending;
    assert(pending_order_list_from_decision(&pending, &hold) == 0);
    assert(pending.count == 0);
    assert(pending.orders == NULL);

    pending_order_list_free(&pending);
    decision_result_free(&hold);
}

static void test_orders_are_deep_copied(void) {
    decision_result_t decision;
    decision_result_init(&decision);
    decision_result_add_order(&decision, "TWSE", "2330", DECISION_ACTION_BUY, 1000, "buy reason");
    decision_result_add_order(&decision, "TPEX", "6488", DECISION_ACTION_SELL, 250, "sell reason");

    pending_order_list_t pending;
    assert(pending_order_list_from_decision(&pending, &decision) == 0);
    assert(pending.count == 2);

    assert(strcmp(pending.orders[0].market, "TWSE") == 0);
    assert(strcmp(pending.orders[0].ticker, "2330") == 0);
    assert(pending.orders[0].action == DECISION_ACTION_BUY);
    assert(pending.orders[0].shares == 1000);
    assert(strcmp(pending.orders[0].reason, "buy reason") == 0);

    assert(strcmp(pending.orders[1].market, "TPEX") == 0);
    assert(strcmp(pending.orders[1].ticker, "6488") == 0);
    assert(pending.orders[1].action == DECISION_ACTION_SELL);
    assert(pending.orders[1].shares == 250);

    /* Deep copy: freeing the source decision must not invalidate pending's
     * own strings. */
    decision_result_free(&decision);
    assert(strcmp(pending.orders[0].reason, "buy reason") == 0);
    assert(strcmp(pending.orders[1].reason, "sell reason") == 0);

    pending_order_list_free(&pending);
}

static void test_list_init_is_safe_to_free(void) {
    pending_order_list_t list;
    pending_order_list_init(&list);
    assert(list.count == 0);
    assert(list.orders == NULL);
    pending_order_list_free(&list); /* must not crash on an already-empty list */
}

int main(void) {
    test_hold_produces_empty_list();
    test_orders_are_deep_copied();
    test_list_init_is_safe_to_free();
    printf("test_pending_order: ALL TESTS PASSED\n");
    return 0;
}
