#ifndef AI_TRADING_CONFIG_H
#define AI_TRADING_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "money.h"

/*
 * trading_config_t holds all fee/tax/rounding parameters that must never be
 * hard-coded. Today the values are filled in by trading_config_default()
 * (which mirrors the defaults from the spec), optionally followed by the
 * environment overrides of trading_config_from_env(); a future change will load
 * these from config/trading.yaml and call trading_config_init() instead.
 * No code outside this struct's producer should assume specific numeric
 * values.
 */
typedef struct {
    /* Buy-side and sell-side commission rate, scaled by RATE_SCALE.
     * Default: 0.001425 -> 1425. Applies symmetrically to buys and sells
     * unless overridden. */
    int64_t commission_rate_scaled;

    /* Sell-side transaction tax rate (Taiwan securities transaction tax),
     * scaled by RATE_SCALE. Default: 0.003 -> 3000. Not applied on buys. */
    int64_t sell_transaction_tax_rate_scaled;

    /* Minimum commission per trade, scaled by MONEY_SCALE, applied after
     * the rate and rounding. Which floor applies depends only on the
     * order's share count (see trading_config_min_commission()):
     *   shares >= board_lot_size -> min_commission_scaled
     *                               (default NT$20, env MIN_COMMISSION_TWD)
     *   shares <  board_lot_size -> min_commission_odd_lot_scaled
     *                               (default NT$1, env MIN_COMMISSION_ODD_LOT_TWD)
     * So 1,500 shares (an odd-lot order) still uses the board-lot floor.
     * 0 disables the corresponding floor. */
    int64_t min_commission_scaled;
    int64_t min_commission_odd_lot_scaled;

    /* Minimum tax per trade, scaled by MONEY_SCALE. 0 disables the floor.
     * Default: 0 (no tax floor). */
    int64_t min_tax_scaled;

    /* Granularity that fee/tax amounts are rounded to, scaled by
     * MONEY_SCALE. Default: MONEY_SCALE (round to the nearest whole TWD
     * dollar, which matches real-world broker statements). */
    int64_t fee_rounding_unit_scaled;

    /* Rounding mode applied when rounding fee/tax amounts to
     * fee_rounding_unit_scaled. Default: ROUND_HALF_UP. */
    rounding_mode_t fee_rounding_mode;

    /* Order/account business rules. All false/true as documented; this is
     * the "no margin, no shorting" invariant from the spec. */
    bool allow_short_selling; /* must stay false in v1 */
    bool allow_margin;        /* must stay false in v1 */

    /* Board lot ("張") size in shares. An order's lot type is derived from
     * its share count: ORDER_LOT_ROUND for a positive multiple of
     * board_lot_size, ORDER_LOT_ODD ("零股") otherwise. */
    int64_t board_lot_size; /* default: 1000 */

    /* true (default): any positive integer share count is accepted.
     * false: the earlier board-lot-only rule set, kept as a control; a
     * share count that is not a multiple of board_lot_size is rejected
     * with ORDER_ERR_ODD_LOT_UNSUPPORTED. Env: ALLOW_ODD_LOT. */
    bool allow_odd_lot;
} trading_config_t;

/* Fills *cfg with the spec-mandated defaults:
 *   commission_rate = 0.001425
 *   sell_transaction_tax_rate = 0.003
 *   min_commission = NT$20 (orders of board_lot_size shares or more)
 *   min_commission_odd_lot = NT$1 (orders under board_lot_size shares)
 *   min_tax = 0
 *   fee_rounding_unit = 1 dollar, mode = ROUND_HALF_UP
 *   allow_short_selling = false, allow_margin = false
 *   board_lot_size = 1000, allow_odd_lot = true
 */
void trading_config_default(trading_config_t *cfg);

/* Default commission floors in whole TWD. Change these two numbers to
 * change the default schedule. */
#define TRADING_DEFAULT_MIN_COMMISSION_TWD 20
#define TRADING_DEFAULT_MIN_COMMISSION_ODD_LOT_TWD 1

/* The commission floor (scaled by MONEY_SCALE) for an order of `shares`
 * shares: cfg->min_commission_odd_lot_scaled when
 * 0 < shares < cfg->board_lot_size, otherwise cfg->min_commission_scaled.
 * With board_lot_size <= 0 there is no lot concept and the board-lot floor
 * always applies. */
int64_t trading_config_min_commission(const trading_config_t *cfg, int64_t shares);

/* trading_config_default() followed by any overrides found in the
 * environment. bank_server builds its config with this, so fee floors and
 * the odd-lot switch can be changed for a run without recompiling.
 * Accepted variables (unset or empty keeps the default; a malformed or
 * negative value prints a warning to stderr and keeps the default):
 *   ALLOW_ODD_LOT               "true"/"1" or "false"/"0"
 *   MIN_COMMISSION_TWD          whole dollars, floor for >= 1 board lot
 *   MIN_COMMISSION_ODD_LOT_TWD  whole dollars, floor for < 1 board lot
 * See config.c for details. */
void trading_config_from_env(trading_config_t *cfg);

#endif /* AI_TRADING_CONFIG_H */
