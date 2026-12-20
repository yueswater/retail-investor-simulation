#include "money.h"

#include <limits.h>

bool money_add(int64_t a, int64_t b, int64_t *out) {
    if (b > 0 && a > INT64_MAX - b) return false;
    if (b < 0 && a < INT64_MIN - b) return false;
    *out = a + b;
    return true;
}

bool money_sub(int64_t a, int64_t b, int64_t *out) {
    if (b == INT64_MIN) return false; /* -b would overflow */
    return money_add(a, -b, out);
}

bool money_mul_shares_price(int64_t shares, int64_t price_scaled, int64_t *out_value_scaled) {
    __int128 wide = (__int128)shares * (__int128)price_scaled;
    if (wide > (__int128)INT64_MAX || wide < (__int128)INT64_MIN) return false;
    *out_value_scaled = (int64_t)wide;
    return true;
}

int64_t money_round(int64_t value_scaled, int64_t unit_scaled, rounding_mode_t mode) {
    if (unit_scaled <= 0) return value_scaled;

    int sign = (value_scaled < 0) ? -1 : 1;
    __int128 abs_val = (value_scaled < 0) ? -(__int128)value_scaled : (__int128)value_scaled;
    __int128 unit = (__int128)unit_scaled;

    __int128 quotient = abs_val / unit;
    __int128 remainder = abs_val % unit;

    switch (mode) {
        case ROUND_DOWN:
            /* truncate toward zero: keep quotient as-is */
            break;
        case ROUND_UP:
            if (remainder != 0) quotient += 1;
            break;
        case ROUND_HALF_UP:
        default:
            if (remainder * 2 >= unit) quotient += 1;
            break;
    }

    __int128 result = quotient * unit;
    return (int64_t)(sign * result);
}

bool money_apply_rate_rounded(int64_t amount_scaled, int64_t rate_scaled,
                               int64_t round_unit_scaled, rounding_mode_t mode,
                               int64_t *out_scaled) {
    /* amount_scaled is scaled by MONEY_SCALE, rate_scaled is scaled by
     * RATE_SCALE. raw_fee_scaled (still in MONEY_SCALE units) =
     * amount_scaled * rate_scaled / RATE_SCALE. Use 128-bit intermediate to
     * avoid overflow on the multiplication. */
    __int128 wide = (__int128)amount_scaled * (__int128)rate_scaled;
    __int128 divided = wide / (__int128)RATE_SCALE;
    __int128 remainder = wide % (__int128)RATE_SCALE;

    /* Round the division itself to the nearest scaled unit first (half-up on
     * the raw fee, independent of round_unit_scaled), to avoid discarding
     * sub-unit precision incorrectly before the final rounding step. */
    if (remainder * 2 >= (__int128)RATE_SCALE && wide >= 0) {
        divided += 1;
    } else if (remainder * 2 <= -(__int128)RATE_SCALE && wide < 0) {
        divided -= 1;
    }

    if (divided > (__int128)INT64_MAX || divided < (__int128)INT64_MIN) return false;

    int64_t raw_fee_scaled = (int64_t)divided;
    *out_scaled = money_round(raw_fee_scaled, round_unit_scaled, mode);
    return true;
}
