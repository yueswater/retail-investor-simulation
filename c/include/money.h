#ifndef AI_TRADING_MONEY_H
#define AI_TRADING_MONEY_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Fixed-point money/price representation.
 *
 * All monetary amounts (cash, fees, realized/unrealized PnL) and all prices
 * (including VWAP, average cost, reference price) are stored as int64_t
 * integers scaled by MONEY_SCALE. One "scaled unit" equals 1 / MONEY_SCALE
 * TWD. With MONEY_SCALE = 10000 we get 4 decimal digits of precision on
 * prices (as required) and plenty of headroom on money amounts.
 *
 * Example: NT$123.4567 is stored as 1234567 (123.4567 * 10000).
 *
 * Rates (commission rate, tax rate) are stored separately, scaled by
 * RATE_SCALE = 1,000,000 (6 decimal digits), e.g. 0.001425 -> 1425.
 *
 * float/double must never be used for money or price values anywhere in
 * this codebase.
 */

#define MONEY_SCALE 10000LL
#define RATE_SCALE 1000000LL

typedef enum {
    ROUND_DOWN = 0,    /* truncate toward zero */
    ROUND_HALF_UP = 1, /* round half away from zero (typical TW market convention) */
    ROUND_UP = 2       /* always round away from zero on any remainder */
} rounding_mode_t;

/* Safe arithmetic helpers. All return false (and leave *out untouched or set
 * to 0) on overflow, true on success. Using these everywhere means callers
 * can detect and reject pathological inputs instead of silently wrapping. */
bool money_add(int64_t a, int64_t b, int64_t *out);
bool money_sub(int64_t a, int64_t b, int64_t *out);

/* Computes shares * price_scaled using a 128-bit intermediate to avoid
 * overflow, and checks that the result fits back into int64_t before
 * returning it. shares is an unscaled integer share count; price_scaled is
 * scaled by MONEY_SCALE. The result is scaled by MONEY_SCALE as well
 * (money-scale and price-scale are the same scale by design). */
bool money_mul_shares_price(int64_t shares, int64_t price_scaled, int64_t *out_value_scaled);

/* Rounds value_scaled to the nearest multiple of unit_scaled (unit_scaled
 * must be > 0) using the given rounding mode. Used to implement "round fees
 * to the nearest dollar" (unit_scaled = MONEY_SCALE) or similar rules. */
int64_t money_round(int64_t value_scaled, int64_t unit_scaled, rounding_mode_t mode);

/* Applies a rate (rate_scaled / RATE_SCALE) to amount_scaled using a 128-bit
 * intermediate, then rounds the result to the nearest multiple of
 * round_unit_scaled using mode. This is the canonical way to compute
 * commission/tax amounts from a trade's gross amount. Returns false on
 * overflow (amount left untouched). */
bool money_apply_rate_rounded(int64_t amount_scaled, int64_t rate_scaled,
                               int64_t round_unit_scaled, rounding_mode_t mode,
                               int64_t *out_scaled);

#endif /* AI_TRADING_MONEY_H */
