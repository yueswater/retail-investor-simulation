#ifndef AI_TRADING_PORTFOLIO_H
#define AI_TRADING_PORTFOLIO_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"

/*
 * Portfolio (positions) module.
 *
 * Owns the pure calculations around a single position row (weighted
 * average cost on buy, realized PnL on sell, unrealized PnL at any time)
 * plus read helpers. The actual atomic mutation of a position as part of a
 * trade fill lives in ledger.c (which must run inside the same SQLite
 * transaction as the cash and trade-history updates); the functions here
 * are pure/computational so they can be unit-tested without a DB and so
 * ledger.c isn't duplicating this arithmetic.
 */

typedef struct {
    char account_id[ACCOUNT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    int64_t shares;
    int64_t average_cost_scaled;
    int64_t reference_price_scaled; /* caller-supplied valuation price, not persisted here */
    int64_t unrealized_pnl_scaled;  /* (reference_price - average_cost) * shares */
} position_t;

typedef enum {
    PORTFOLIO_OK = 0,
    PORTFOLIO_NOT_FOUND,
    PORTFOLIO_ERR_DB,
    PORTFOLIO_ERR_INVALID_ARGUMENT
} portfolio_result_t;

/* Loads the current position for (account_id, ticker, market). Returns
 * PORTFOLIO_NOT_FOUND (not an error) if the account holds none; *out is
 * zeroed in that case (shares = 0, average_cost = 0). */
portfolio_result_t portfolio_get(sqlite3 *db, const char *account_id, const char *ticker,
                                  const char *market, position_t *out);

/* Fills out_positions (capacity max_positions) with every position this
 * account currently holds (shares > 0). *num_out receives the count.
 * Returns PORTFOLIO_ERR_DB on failure. */
portfolio_result_t portfolio_list_by_account(sqlite3 *db, const char *account_id,
                                              position_t *out_positions, int max_positions,
                                              int *num_out);

/* Pure helper: unrealized PnL = (reference_price_scaled - average_cost_scaled) * shares.
 * Returns false on overflow. */
bool portfolio_compute_unrealized_pnl(int64_t shares, int64_t average_cost_scaled,
                                       int64_t reference_price_scaled, int64_t *out_pnl_scaled);

/* Pure helper: new weighted average cost after buying buy_shares at a
 * total cost (gross + fees) of buy_total_cost_scaled, added to an existing
 * position of old_shares at old_average_cost_scaled. Returns false on
 * overflow or invalid (non-positive) resulting share count. */
bool portfolio_weighted_average_cost(int64_t old_shares, int64_t old_average_cost_scaled,
                                     int64_t buy_shares, int64_t buy_total_cost_scaled,
                                     int64_t *out_new_average_cost_scaled);

/* Pure helper: realized PnL booked by selling sell_shares out of a
 * position whose average cost is average_cost_scaled, for net proceeds
 * (after commission+tax) of net_proceeds_scaled. Returns false on
 * overflow. */
bool portfolio_realized_pnl_on_sell(int64_t sell_shares, int64_t average_cost_scaled,
                                     int64_t net_proceeds_scaled, int64_t *out_realized_pnl_scaled);

/* Pure helper: average cost per share for a position whose total cost is
 * total_cost_scaled spread over shares (> 0) shares, rounded half away
 * from zero to 1/MONEY_SCALE TWD -- the same rounding
 * portfolio_weighted_average_cost() uses on a buy. Used by corporate
 * actions (src/corporate_actions.c) to re-derive the average after a
 * stock dividend, capital reduction or share conversion changes the share
 * count while the total cost is carried over. Because only the per-share
 * average is stored, shares x result can differ from total_cost_scaled by
 * at most shares / 2 scaled units. Returns false on shares <= 0 or
 * overflow. */
bool portfolio_average_cost_from_total(int64_t total_cost_scaled, int64_t shares,
                                       int64_t *out_average_cost_scaled);

#endif /* AI_TRADING_PORTFOLIO_H */
