/*
 * test_decision_validate.c
 *
 * Pure-logic unit tests for decision_validate.{h,c}. No dependency on
 * libcurl/cJSON/SQLite -- compiles and runs with a bare gcc and the C
 * standard library, which is exactly what makes it possible to verify
 * this logic on a machine missing those -dev packages.
 *
 * Covers (per project spec):
 *   - UTF-8 codepoint counting is correct (not byte-length based)
 *   - action enum validation: legal ("BUY"/"SELL") vs illegal values
 *   - shares validation: positive integer required, rejects <=0 and non-integers
 *   - reason length validation: exactly-250 is OK, 251 fails
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "decision_validate.h"

static void test_utf8_count_basic(void) {
    assert(utf8_count_codepoints("") == 0);
    assert(utf8_count_codepoints("ABC") == 3);
    assert(utf8_count_codepoints("台積電") == 3); /* 3 CJK codepoints, 9 bytes */
    assert(strlen("台積電") == 9);                 /* byte length != codepoint count */
    assert(utf8_count_codepoints("台積電2330") == 7); /* 3 CJK + 4 ASCII digits */
}

static void test_utf8_count_boundary(void) {
    char buf[1024];
    size_t pos = 0;
    for (int i = 0; i < 250; i++) {
        memcpy(buf + pos, "\xe5\x8f\xb0", 3); /* U+53F0 台 */
        pos += 3;
    }
    buf[pos] = '\0';
    assert(utf8_count_codepoints(buf) == 250);

    memcpy(buf + pos, "\xe5\x8f\xb0", 3);
    pos += 3;
    buf[pos] = '\0';
    assert(utf8_count_codepoints(buf) == 251);
}

static void test_action_from_string(void) {
    decision_action_t act;
    assert(decision_action_from_string("BUY", &act) == 1 && act == DECISION_ACTION_BUY);
    assert(decision_action_from_string("SELL", &act) == 1 && act == DECISION_ACTION_SELL);
    assert(decision_action_from_string("HOLD", &act) == 0); /* HOLD is not a legal action value */
    assert(decision_action_from_string("buy", &act) == 0);   /* case-sensitive */
    assert(decision_action_from_string("", &act) == 0);
    assert(decision_action_from_string(NULL, &act) == 0);
}

static void test_shares_number_validation(void) {
    long out;
    assert(decision_validate_shares_number(1000.0, &out) == 1 && out == 1000);
    assert(decision_validate_shares_number(1.0, &out) == 1 && out == 1);
    assert(decision_validate_shares_number(0.0, &out) == 0);     /* zero is not positive */
    assert(decision_validate_shares_number(-500.0, &out) == 0);  /* negative rejected */
    assert(decision_validate_shares_number(1000.5, &out) == 0);  /* fractional rejected */
}

static void test_validate_order_good(void) {
    decision_result_t r;
    decision_result_init(&r);
    assert(decision_result_add_order(&r, "TWSE", "2330", DECISION_ACTION_BUY, 1000,
                                       "normal reason") == 0);
    assert(decision_result_set_hold_reason(&r, "") == 0);
    size_t bad = 999;
    assert(decision_validate_result(&r, &bad) == DECISION_VALID_OK);
    decision_result_free(&r);
}

static void test_validate_order_bad_shares(void) {
    decision_result_t r;
    decision_result_init(&r);
    decision_result_add_order(&r, "TWSE", "2330", DECISION_ACTION_BUY, 0, "x");
    size_t bad = 999;
    assert(decision_validate_result(&r, &bad) == DECISION_VALID_ERR_SHARES_NONPOSITIVE);
    assert(bad == 0);
    decision_result_free(&r);

    decision_result_t r2;
    decision_result_init(&r2);
    decision_result_add_order(&r2, "TWSE", "2330", DECISION_ACTION_SELL, -10, "x");
    bad = 999;
    assert(decision_validate_result(&r2, &bad) == DECISION_VALID_ERR_SHARES_NONPOSITIVE);
    decision_result_free(&r2);
}

static void test_validate_order_reason_too_long(void) {
    char buf[1024];
    size_t pos = 0;
    for (int i = 0; i < 251; i++) {
        memcpy(buf + pos, "\xe5\x8f\xb0", 3);
        pos += 3;
    }
    buf[pos] = '\0';
    assert(utf8_count_codepoints(buf) == 251);

    decision_result_t r;
    decision_result_init(&r);
    decision_result_add_order(&r, "TWSE", "2330", DECISION_ACTION_BUY, 100, buf);
    size_t bad = 999;
    assert(decision_validate_result(&r, &bad) == DECISION_VALID_ERR_REASON_TOO_LONG);
    assert(bad == 0);
    decision_result_free(&r);

    /* trim to exactly 250 codepoints: must now pass */
    buf[pos - 3] = '\0';
    assert(utf8_count_codepoints(buf) == 250);
    decision_result_t r2;
    decision_result_init(&r2);
    decision_result_add_order(&r2, "TWSE", "2330", DECISION_ACTION_BUY, 100, buf);
    bad = 999;
    assert(decision_validate_result(&r2, &bad) == DECISION_VALID_OK);
    decision_result_free(&r2);
}

static void test_validate_hold_decision(void) {
    decision_result_t hold;
    decision_result_init_hold(&hold, "no clear signal today");
    assert(hold.order_count == 0);
    size_t bad = 999;
    assert(decision_validate_result(&hold, &bad) == DECISION_VALID_OK);
    decision_result_free(&hold);
}

static void test_validate_empty_market_ticker(void) {
    decision_result_t r;
    decision_result_init(&r);
    decision_result_add_order(&r, "", "2330", DECISION_ACTION_BUY, 100, "x");
    size_t bad = 999;
    assert(decision_validate_result(&r, &bad) == DECISION_VALID_ERR_MARKET_EMPTY);
    decision_result_free(&r);

    decision_result_t r2;
    decision_result_init(&r2);
    decision_result_add_order(&r2, "TWSE", "", DECISION_ACTION_BUY, 100, "x");
    bad = 999;
    assert(decision_validate_result(&r2, &bad) == DECISION_VALID_ERR_TICKER_EMPTY);
    decision_result_free(&r2);
}

int main(void) {
    test_utf8_count_basic();
    test_utf8_count_boundary();
    test_action_from_string();
    test_shares_number_validation();
    test_validate_order_good();
    test_validate_order_bad_shares();
    test_validate_order_reason_too_long();
    test_validate_hold_decision();
    test_validate_empty_market_ticker();
    printf("test_decision_validate: ALL TESTS PASSED\n");
    return 0;
}
