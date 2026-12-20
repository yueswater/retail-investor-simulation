#include "config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void trading_config_default(trading_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->commission_rate_scaled = 1425;              /* 0.001425 */
    cfg->sell_transaction_tax_rate_scaled = 3000;     /* 0.003 */
    cfg->min_commission_scaled = TRADING_DEFAULT_MIN_COMMISSION_TWD * MONEY_SCALE;
    cfg->min_commission_odd_lot_scaled = TRADING_DEFAULT_MIN_COMMISSION_ODD_LOT_TWD * MONEY_SCALE;
    cfg->min_tax_scaled = 0;                          /* no tax floor */
    cfg->fee_rounding_unit_scaled = MONEY_SCALE;      /* round to whole dollar */
    cfg->fee_rounding_mode = ROUND_HALF_UP;
    cfg->allow_short_selling = false;
    cfg->allow_margin = false;
    cfg->board_lot_size = 1000;
    cfg->allow_odd_lot = true;
}

int64_t trading_config_min_commission(const trading_config_t *cfg, int64_t shares) {
    if (cfg->board_lot_size > 0 && shares > 0 && shares < cfg->board_lot_size) {
        return cfg->min_commission_odd_lot_scaled;
    }
    return cfg->min_commission_scaled;
}

/* ASCII case-insensitive equality; avoids strcasecmp() so this file needs
 * no POSIX feature macros. */
static bool ascii_ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static void env_bool(const char *name, bool *inout) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') return;
    if (ascii_ieq(v, "true") || strcmp(v, "1") == 0) {
        *inout = true;
    } else if (ascii_ieq(v, "false") || strcmp(v, "0") == 0) {
        *inout = false;
    } else {
        fprintf(stderr,
                "warning: %s=\"%s\" is not one of true/1/false/0; keeping default (%s)\n", name, v,
                *inout ? "true" : "false");
    }
}

/* Whole, non-negative TWD amount -> *inout_scaled (MONEY_SCALE units). The
 * whole string must be decimal digits (no sign, no fraction, no trailing
 * text), and the scaled result must fit in int64_t. */
static void env_whole_twd(const char *name, int64_t *inout_scaled) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') return;

    bool ok = true;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9') {
            ok = false;
            break;
        }
    }
    long long dollars = 0;
    if (ok) {
        errno = 0;
        char *end = NULL;
        dollars = strtoll(v, &end, 10);
        if (errno != 0 || end == v || *end != '\0' || dollars < 0 ||
            dollars > INT64_MAX / MONEY_SCALE) {
            ok = false;
        }
    }
    if (!ok) {
        fprintf(stderr,
                "warning: %s=\"%s\" is not a non-negative whole number of TWD; keeping default "
                "(NT$%lld)\n",
                name, v, (long long)(*inout_scaled / MONEY_SCALE));
        return;
    }
    *inout_scaled = (int64_t)dollars * MONEY_SCALE;
}

/*
 * Environment overrides, applied on top of trading_config_default():
 *
 *   ALLOW_ODD_LOT               "true" or "1" opens odd-lot orders (the
 *                               default); "false" or "0" restores the
 *                               board-lot-only rule set. true/false are
 *                               case-insensitive.
 *   MIN_COMMISSION_TWD          whole TWD, e.g. "20". Commission floor for
 *                               orders of board_lot_size shares or more.
 *   MIN_COMMISSION_ODD_LOT_TWD  whole TWD, e.g. "1". Commission floor for
 *                               orders of fewer than board_lot_size shares.
 *
 * An unset or empty variable keeps the default. Anything else that cannot
 * be parsed (a sign, a fraction, trailing text, a negative number, or an
 * amount too large to scale) prints a warning naming the variable to
 * stderr and keeps the default; it is never silently accepted. "0" is a
 * valid amount and disables that floor.
 */
void trading_config_from_env(trading_config_t *cfg) {
    trading_config_default(cfg);
    env_bool("ALLOW_ODD_LOT", &cfg->allow_odd_lot);
    env_whole_twd("MIN_COMMISSION_TWD", &cfg->min_commission_scaled);
    env_whole_twd("MIN_COMMISSION_ODD_LOT_TWD", &cfg->min_commission_odd_lot_scaled);
}
