#include <stdint.h>

#include "money.h"
#include "test_helpers.h"

static void test_basic_arithmetic(void) {
    int64_t out;
    T_ASSERT(money_add(100, 200, &out));
    T_ASSERT_EQ_I64(out, 300);

    T_ASSERT(money_sub(500, 200, &out));
    T_ASSERT_EQ_I64(out, 300);

    T_ASSERT(!money_add(INT64_MAX, 1, &out));
    T_ASSERT(!money_sub(INT64_MIN, 1, &out));
}

static void test_mul_shares_price(void) {
    int64_t out;
    /* 1000 shares * 100.5000 (scaled: 1005000) = 100,500.0000 (scaled: 1005000000) */
    T_ASSERT(money_mul_shares_price(1000, 1005000, &out));
    T_ASSERT_EQ_I64(out, 1005000000LL);

    /* overflow case */
    T_ASSERT(!money_mul_shares_price(INT64_MAX, 2, &out));
}

static void test_rounding(void) {
    /* Round 123.4 (scaled by 10 for this toy unit) to nearest whole unit */
    T_ASSERT_EQ_I64(money_round(1234, 10, ROUND_HALF_UP), 1230);
    T_ASSERT_EQ_I64(money_round(1235, 10, ROUND_HALF_UP), 1240);
    T_ASSERT_EQ_I64(money_round(1235, 10, ROUND_DOWN), 1230);
    T_ASSERT_EQ_I64(money_round(1231, 10, ROUND_UP), 1240);
    T_ASSERT_EQ_I64(money_round(-1235, 10, ROUND_HALF_UP), -1240);
}

static void test_apply_rate_rounded(void) {
    /* commission_rate = 0.001425, gross = 100,000 TWD (scaled = 1,000,000,000)
     * raw fee = 100000 * 0.001425 = 142.5 -> rounds to 143 (half-up, to the
     * nearest whole dollar, scaled unit = MONEY_SCALE). */
    int64_t gross_scaled = 100000LL * MONEY_SCALE;
    int64_t fee_scaled;
    T_ASSERT(money_apply_rate_rounded(gross_scaled, 1425 /* 0.001425 * RATE_SCALE */, MONEY_SCALE,
                                       ROUND_HALF_UP, &fee_scaled));
    T_ASSERT_EQ_I64(fee_scaled, 143LL * MONEY_SCALE);

    /* sell_transaction_tax_rate = 0.003 on the same gross -> 300.0 exactly */
    int64_t tax_scaled;
    T_ASSERT(money_apply_rate_rounded(gross_scaled, 3000 /* 0.003 * RATE_SCALE */, MONEY_SCALE,
                                       ROUND_HALF_UP, &tax_scaled));
    T_ASSERT_EQ_I64(tax_scaled, 300LL * MONEY_SCALE);
}

int main(void) {
    test_basic_arithmetic();
    test_mul_shares_price();
    test_rounding();
    test_apply_rate_rounded();
    printf("test_money: all passed\n");
    return 0;
}
