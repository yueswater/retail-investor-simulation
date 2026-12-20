#ifndef AI_TRADING_ORDER_H
#define AI_TRADING_ORDER_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"
#include "config.h"

/*
 * Order module: order struct, submission-time validation, and the pure
 * fill-time validation rules the broker/ledger re-check at execution.
 *
 * Design note on WHEN cash/shares sufficiency is checked:
 * execution_price = VWAP(T+1), which is not known at submission time (T).
 * So "買進金額+費用 <= 可用現金" cannot be evaluated when the order is
 * placed -- it is evaluated by order_validate_buy_fill() at execution
 * time, using the actual VWAP(T+1), and it is re-evaluated fresh for every
 * single fill inside ledger.c's atomic transaction (so concurrent/batched
 * settlement always sees the true current cash balance, with sells
 * processed before buys per a fixed, auditable order -- see broker.c).
 * order_validate_submission() covers everything that IS knowable at
 * submission time: authentication/ownership, tradability, share-count
 * validity, duplicate orders, and the same-day wash-trade ban.
 */

typedef enum { ORDER_SIDE_BUY, ORDER_SIDE_SELL } order_side_t;

typedef enum {
    ORDER_LOT_ROUND, /* 整張: shares is a positive multiple of board_lot_size */
    ORDER_LOT_ODD    /* 零股: any other positive share count (needs cfg->allow_odd_lot) */
} order_lot_type_t;

typedef enum {
    ORDER_STATUS_PENDING,
    ORDER_STATUS_FILLED,
    ORDER_STATUS_REJECTED,
    ORDER_STATUS_UNFILLED_NO_VWAP,
    ORDER_STATUS_CANCELLED
} order_status_t;

typedef enum {
    ORDER_OK = 0,
    ORDER_ERR_ACCOUNT_NOT_FOUND,
    ORDER_ERR_ACCOUNT_INACTIVE,
    ORDER_ERR_ACCOUNT_NOT_VERIFIED,
    ORDER_ERR_TICKER_NOT_TRADABLE,  /* not in tradable universe, suspended, or delisted */
    ORDER_ERR_INVALID_SHARES,       /* non-positive share count */
    ORDER_ERR_ODD_LOT_UNSUPPORTED,  /* not a board-lot multiple while cfg->allow_odd_lot is false */
    ORDER_ERR_INSUFFICIENT_CASH,    /* fill-time only */
    ORDER_ERR_INSUFFICIENT_SHARES,  /* sell: shares > held shares */
    ORDER_ERR_DUPLICATE_ORDER,
    ORDER_ERR_WASH_TRADE_SAME_DAY,  /* opposite-side order already exists for this ticker today */
    ORDER_ERR_NO_VWAP,              /* fill-time only */
    ORDER_ERR_DB,
    ORDER_ERR_INVALID_ARGUMENT
} order_validation_result_t;

typedef struct {
    int64_t order_id;
    char client_order_id[CLIENT_ORDER_ID_MAXLEN];
    char account_id[ACCOUNT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    order_side_t side;
    order_lot_type_t lot_type; /* derived from shares, see order_lot_type_for_shares() */
    int64_t shares;
    int64_t trade_date;       /* YYYYMMDD, day the order was placed (T) */
    int64_t settlement_date;  /* YYYYMMDD, day whose VWAP executes it (T+1) */
    order_status_t status;
    char reject_reason[REJECT_REASON_MAXLEN];
    int64_t created_at;
} order_t;

/* ---- Pure, DB-free validation rules (unit-testable without SQLite) ---- */

/* The lot type implied by a share count: ORDER_LOT_ROUND when shares is a
 * positive multiple of cfg->board_lot_size, ORDER_LOT_ODD otherwise. With
 * board_lot_size <= 0 there is no lot concept and every count is ROUND.
 * This is the only source of an order's lot_type. */
order_lot_type_t order_lot_type_for_shares(const trading_config_t *cfg, int64_t shares);

/* Validates the share count: shares <= 0 -> ORDER_ERR_INVALID_SHARES; a
 * count that is not a multiple of cfg->board_lot_size while
 * cfg->allow_odd_lot is false -> ORDER_ERR_ODD_LOT_UNSUPPORTED; otherwise
 * ORDER_OK. Any positive integer is accepted when allow_odd_lot is true. */
order_validation_result_t order_validate_shares(const trading_config_t *cfg, int64_t shares);

/* Fill-time buy check: execution_price_scaled * shares + fees_scaled <=
 * available_cash_scaled. Returns ORDER_ERR_INSUFFICIENT_CASH if not, or
 * ORDER_OK. Uses overflow-safe arithmetic; returns ORDER_ERR_INVALID_ARGUMENT
 * on overflow instead of silently wrapping. */
order_validation_result_t order_validate_buy_fill(int64_t available_cash_scaled,
                                                    int64_t execution_price_scaled, int64_t shares,
                                                    int64_t fees_scaled);

/* Fill-time sell check: shares <= held_shares. */
order_validation_result_t order_validate_sell_fill(int64_t held_shares, int64_t shares);

/* ---- DB-backed submission-time validation + persistence ---- */

/* lot_type is IGNORED and kept only for source compatibility with existing
 * callers: the stored lot type is always derived from `shares` with
 * order_lot_type_for_shares(), so a caller can never record a lot type that
 * contradicts the share count (and callers that still pass ORDER_LOT_ROUND
 * for every order keep working when they submit odd lots).
 *
 * Performs every submission-time check (account active+verified, ticker
 * tradable on trade_date, share count/lot validity, duplicate
 * client_order_id, duplicate same-side same-day order, same-day
 * opposite-side wash-trade ban) and, if all pass, inserts a new PENDING
 * order row. account_id MUST already have been resolved from a verified
 * session token by the caller (see auth_verify_session) -- this function
 * does not perform authentication itself, only authorization-adjacent
 * business checks once the caller is known.
 *
 * If client_order_id was already submitted for this account AND matches
 * an existing order with the same ticker/market/side/trade_date, this is
 * treated as an idempotent retry: *out_order is filled from the existing
 * row and ORDER_OK is returned (no new row is created). If
 * client_order_id collides with a DIFFERENT order, ORDER_ERR_DUPLICATE_ORDER
 * is returned.
 */
order_validation_result_t order_submit(sqlite3 *db, const trading_config_t *cfg,
                                        const char *account_id, const char *client_order_id,
                                        const char *ticker, const char *market, order_side_t side,
                                        order_lot_type_t lot_type, int64_t shares,
                                        int64_t trade_date, int64_t settlement_date,
                                        order_t *out_order);

/* Loads an order by id, enforcing that it belongs to owner_account_id
 * (returns ORDER_ERR_ACCOUNT_NOT_FOUND if the order exists but belongs to
 * a different account -- callers must pass the account_id resolved from
 * the caller's session, never a caller-claimed id, to get real isolation). */
order_validation_result_t order_get(sqlite3 *db, int64_t order_id, const char *owner_account_id,
                                     order_t *out_order);

/* Phase 5 addition (purely additive read-side helper for the HTTP API's
 * GET /orders/me -- does not change any existing order.c business logic).
 * Fills out_orders (capacity max_orders) with every order belonging to
 * owner_account_id, most recent first (order_id DESC). *num_out receives
 * the count. Returns ORDER_ERR_DB on failure. Isolation note: the caller
 * MUST have resolved owner_account_id from a verified session token (see
 * auth_verify_session) -- this function trusts whatever account_id it is
 * given, exactly like order_get(). */
order_validation_result_t order_list_by_account(sqlite3 *db, const char *owner_account_id,
                                                 order_t *out_orders, int max_orders, int *num_out);

#endif /* AI_TRADING_ORDER_H */
