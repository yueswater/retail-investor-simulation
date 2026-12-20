#ifndef AI_TRADING_ACCOUNT_H
#define AI_TRADING_ACCOUNT_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"

/*
 * Account module.
 *
 * Every agent gets exactly one account, created once with the fixed
 * starting cash balance (NT$10,000,000 per the spec) and zero holdings.
 * No margin, no short selling, no overdraft: cash_balance must never go
 * negative, and that invariant is enforced by ledger.c inside each trade's
 * atomic transaction, not here. This module only owns the account row
 * itself (cash_balance, realized_pnl, status flags) and read-side
 * summaries that join in current holdings.
 */

typedef struct {
    char account_id[ACCOUNT_ID_MAXLEN];
    int64_t cash_balance_scaled;
    int64_t reserved_cash_scaled; /* always 0 in v1; reserved for future limit-order support */
    int64_t realized_pnl_scaled;
    bool is_active;
    bool is_verified;
    int64_t created_at;
} account_t;

/* Account summary with holdings rolled up -- this is the struct meant for
 * "give me the full picture of this account" queries. unrealized_pnl /
 * holdings_market_value require a reference price per position, supplied
 * by the caller via the positions table's cached reference semantics
 * (portfolio.c keeps per-position average_cost; this module computes
 * market value using whatever `reference_price_scaled` the caller resolves
 * per ticker, typically today's close or latest VWAP). */
typedef struct {
    char account_id[ACCOUNT_ID_MAXLEN];
    int64_t cash_balance_scaled;
    int64_t available_cash_scaled; /* cash_balance - reserved_cash */
    int64_t holdings_market_value_scaled;
    int64_t total_equity_scaled; /* cash_balance + holdings_market_value */
    int64_t realized_pnl_scaled;
    int64_t unrealized_pnl_scaled;
    /* Dividend / capital-return cash this account is entitled to but has
     * not been paid yet (corporate_actions_cash_receivable(): the
     * agent-safe amount). Not included in cash_balance or total_equity,
     * whose meaning is unchanged. */
    int64_t cash_receivable_scaled;
} account_summary_t;

typedef enum {
    ACCOUNT_OK = 0,
    ACCOUNT_ERR_ALREADY_EXISTS,
    ACCOUNT_ERR_NOT_FOUND,
    ACCOUNT_ERR_INVALID_ARGUMENT,
    ACCOUNT_ERR_DB
} account_result_t;

/* Creates a brand-new account with the given starting cash
 * (initial_cash_scaled, scaled by MONEY_SCALE) and sets its password via
 * auth_set_password(). is_verified defaults to true (research accounts are
 * considered pre-verified); is_active defaults to true. Fails with
 * ACCOUNT_ERR_ALREADY_EXISTS if account_id is already taken. */
account_result_t account_create(sqlite3 *db, const char *account_id, const char *password,
                                 int64_t initial_cash_scaled);

/* Loads the raw account row. Returns ACCOUNT_ERR_NOT_FOUND if it doesn't
 * exist. */
account_result_t account_get(sqlite3 *db, const char *account_id, account_t *out);

/* Loads the account plus a rolled-up summary of all its positions, using
 * positions.average_cost as the unrealized-PnL cost basis and
 * market_daily_bars' latest available close/VWAP (as_of_date) as the
 * reference price for each held ticker. as_of_date is a YYYYMMDD int; pass
 * 0 to use each position's own last-known reference automatically being
 * its average_cost (i.e. zero unrealized PnL) when no bar is found. */
account_result_t account_get_summary(sqlite3 *db, const char *account_id, int64_t as_of_date,
                                      account_summary_t *out);

#endif /* AI_TRADING_ACCOUNT_H */
