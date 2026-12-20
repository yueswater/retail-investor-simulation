/* No POSIX function is needed today; the macros are defined anyway so a
 * later addition does not depend on the build's forced -include of
 * sys/select.h to see its declaration on macOS. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include "corporate_actions.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "money.h"
#include "portfolio.h"

/*
 * How each rule moves the numbers the disposition measure is built from.
 * "cost" below is the position's total cost = shares x average_cost (both
 * as stored); "cash" is accounts.cash_balance; realized P&L is
 * accounts.realized_pnl, which no rule here ever writes. Realized P&L is
 * only booked by a later SELL (src/ledger.c: net proceeds - shares sold x
 * average cost at that time).
 *
 * a. Cash dividend. On the ex-date: shares, average cost and cost are
 *    unchanged; entitlement = floor(shares held x cash per share) whole
 *    TWD becomes a receivable. On payment_date (if known and within the
 *    market data): cash += entitlement, receivable -> 0. Realized P&L
 *    unchanged at both steps. The dividend is income recorded in the
 *    ledger, not a reduction of cost, so the ex-date price drop shows as
 *    an unrealized loss that the receivable / cash offsets.
 *
 * b. Stock dividend. On the ex-date: shares += floor(shares x ratio)
 *    (the dropped fraction is recorded, its cash-in-lieu is ignored);
 *    cost is carried over unchanged, so average cost = round_half_up(cost
 *    / new shares). Cash and realized P&L unchanged. New shares are added
 *    on the ex-date, not on share_tradable_date (simplification).
 *
 * c. Cash and stock dividend: (a) and (b) from the same row, both
 *    computed on the shares held before the event, so the new shares
 *    earn no cash from this event. If one of the two amounts is empty,
 *    the other is applied and the row is PARTIAL_MISSING_FIELD.
 *
 * d. Capital reduction / par-value change. On ex_date: shares =
 *    floor(shares x share_exchange_ratio) (fraction recorded, cash-in-lieu
 *    ignored); returned cash = floor(old shares x cash_return_per_share)
 *    whole TWD becomes a receivable paid on payment_date; cost falls by
 *    exactly that returned cash and is otherwise carried over, so average
 *    cost = round_half_up((old cost - returned cash) / new shares). Cash
 *    moves only on payment_date; realized P&L never. A par-value change
 *    with an empty cash_return_per_share returns no cash (a par-value
 *    change does not return capital); a capital reduction with an empty
 *    one is not applied.
 *
 * e. Share conversion. On ex_date the old position is closed (shares 0)
 *    and floor(shares x share_exchange_ratio) shares of target_market /
 *    target_ticker are added, carrying the whole old cost; if the account
 *    already holds the target, the two costs are added and averaged over
 *    the combined shares. Cash (no cash-in-lieu) and realized P&L
 *    unchanged.
 *
 * Rounding residue: only the per-share average is stored, rounded to
 * 1/MONEY_SCALE TWD, so after (b), (d) or (e) shares x average cost can
 * differ from the carried cost by at most shares / 2 scaled units
 * (e.g. 0.05 TWD on 1,000 shares). The ledger keeps cost_basis_before and
 * cost_basis_after so the residue is visible; it is not booked anywhere.
 */

/* ---- small helpers ------------------------------------------------------- */

static void copy_text(sqlite3_stmt *stmt, int col, char *out, size_t out_size) {
    const unsigned char *text = sqlite3_column_text(stmt, col);
    out[0] = '\0';
    if (text == NULL) return;
    strncpy(out, (const char *)text, out_size - 1);
    out[out_size - 1] = '\0';
}

static void bind_text_or_null(sqlite3_stmt *stmt, int idx, const char *text) {
    if (text != NULL && text[0] != '\0') {
        sqlite3_bind_text(stmt, idx, text, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, idx);
    }
}

static void bind_date_or_null(sqlite3_stmt *stmt, int idx, int64_t yyyymmdd) {
    if (yyyymmdd > 0) {
        sqlite3_bind_int64(stmt, idx, yyyymmdd);
    } else {
        sqlite3_bind_null(stmt, idx);
    }
}

static ca_result_t rollback_and(sqlite3 *db, ca_result_t rc) {
    sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
    return rc;
}

/* Runs a single-value integer query with up to two text parameters
 * (NULL = not bound). A NULL result or no row gives `fallback`. */
static bool query_int64(sqlite3 *db, const char *sql, const char *t1, const char *t2, int64_t fallback,
                        int64_t *out) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    int idx = 1;
    if (t1) sqlite3_bind_text(stmt, idx++, t1, -1, SQLITE_TRANSIENT);
    if (t2) sqlite3_bind_text(stmt, idx++, t2, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    bool ok = (rc == SQLITE_ROW || rc == SQLITE_DONE);
    *out = fallback;
    if (rc == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL) *out = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return ok;
}

/* ---- pure arithmetic ----------------------------------------------------- */

bool corporate_actions_cash_amount(int64_t shares, int64_t per_share_e12, int64_t *out_scaled) {
    if (shares < 0 || per_share_e12 < 0) return false;
    /* Exact product in units of 10^-12 TWD, then truncated to whole TWD
     * (both factors are >= 0, so integer division truncates toward zero). */
    __int128 exact = (__int128)shares * (__int128)per_share_e12;
    __int128 whole_twd = exact / (__int128)CA_PER_SHARE_SCALE;
    __int128 scaled = whole_twd * (__int128)MONEY_SCALE;
    if (scaled > (__int128)INT64_MAX) return false;
    *out_scaled = (int64_t)scaled;
    return true;
}

bool corporate_actions_scale_shares(int64_t shares, int64_t ratio_e12, int64_t *out_shares,
                                    int64_t *out_fraction_e12) {
    if (shares < 0 || ratio_e12 < 0) return false;
    __int128 exact = (__int128)shares * (__int128)ratio_e12;
    __int128 whole = exact / (__int128)CA_PER_SHARE_SCALE;
    __int128 fraction = exact % (__int128)CA_PER_SHARE_SCALE;
    if (whole > (__int128)INT64_MAX) return false;
    *out_shares = (int64_t)whole;
    *out_fraction_e12 = (int64_t)fraction; /* < 10^12, always fits */
    return true;
}

/* ---- events -------------------------------------------------------------- */

typedef struct {
    char event_id[CA_EVENT_ID_MAXLEN];
    char market[MARKET_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char action_type[CA_ACTION_TYPE_MAXLEN];
    int64_t ex_date;
    bool has_cash;
    int64_t cash_e12;
    bool has_stock;
    int64_t stock_e12;
    bool has_exchange;
    int64_t exchange_e12;
    bool has_cash_return;
    int64_t cash_return_e12;
    bool has_indicative;
    int64_t indicative_e12;
    int64_t announced_date; /* final cash amount's announcement, 0 if empty */
    int64_t payment_date;   /* 0 if empty */
    char target_market[MARKET_MAXLEN];
    char target_ticker[TICKER_MAXLEN];
    char currency[16];
    bool bad_column; /* a numeric column holds something other than an integer */
} ca_event_t;

/* Reads a nullable INTEGER column. A REAL or TEXT value (which the loader
 * never writes) marks the event as bad instead of being converted. */
static void read_nullable_int(sqlite3_stmt *stmt, int col, bool *has, int64_t *value, bool *bad) {
    int type = sqlite3_column_type(stmt, col);
    *has = false;
    *value = 0;
    if (type == SQLITE_NULL) return;
    if (type != SQLITE_INTEGER) {
        *bad = true;
        return;
    }
    *has = true;
    *value = sqlite3_column_int64(stmt, col);
}

typedef struct {
    ca_event_t *items;
    int count;
    int cap;
} event_list_t;

static bool event_list_push(event_list_t *list, const ca_event_t *ev) {
    if (list->count == list->cap) {
        int new_cap = list->cap ? list->cap * 2 : 32;
        ca_event_t *grown = (ca_event_t *)realloc(list->items, (size_t)new_cap * sizeof(ca_event_t));
        if (!grown) return false;
        list->items = grown;
        list->cap = new_cap;
    }
    list->items[list->count++] = *ev;
    return true;
}

/* Loads events with after < ex_date <= through (and market, if given),
 * in processing order: ex_date, then share conversions after every other
 * type on the same date, then market/ticker/event_id for determinism. */
static bool load_events(sqlite3 *db, const char *market, int64_t after, int64_t through, event_list_t *out) {
    char sql[1024];
    snprintf(sql, sizeof(sql),
             "SELECT event_id, market, ticker, ex_date, action_type, cash_dividend_e12, "
             "stock_dividend_ratio_e12, share_exchange_ratio_e12, cash_return_per_share_e12, "
             "indicative_cash_dividend_e12, cash_amount_announced_date, payment_date, target_market, "
             "target_ticker, currency FROM corporate_actions WHERE ex_date > ? AND ex_date <= ?%s "
             "ORDER BY ex_date, CASE WHEN action_type = 'share_conversion' THEN 1 ELSE 0 END, "
             "market, ticker, event_id;",
             market ? " AND market = ?" : "");
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, after);
    sqlite3_bind_int64(stmt, 2, through);
    if (market) sqlite3_bind_text(stmt, 3, market, -1, SQLITE_TRANSIENT);

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        ca_event_t ev;
        memset(&ev, 0, sizeof(ev));
        copy_text(stmt, 0, ev.event_id, sizeof(ev.event_id));
        copy_text(stmt, 1, ev.market, sizeof(ev.market));
        copy_text(stmt, 2, ev.ticker, sizeof(ev.ticker));
        ev.ex_date = sqlite3_column_int64(stmt, 3);
        copy_text(stmt, 4, ev.action_type, sizeof(ev.action_type));
        read_nullable_int(stmt, 5, &ev.has_cash, &ev.cash_e12, &ev.bad_column);
        read_nullable_int(stmt, 6, &ev.has_stock, &ev.stock_e12, &ev.bad_column);
        read_nullable_int(stmt, 7, &ev.has_exchange, &ev.exchange_e12, &ev.bad_column);
        read_nullable_int(stmt, 8, &ev.has_cash_return, &ev.cash_return_e12, &ev.bad_column);
        read_nullable_int(stmt, 9, &ev.has_indicative, &ev.indicative_e12, &ev.bad_column);
        bool has_date = false;
        read_nullable_int(stmt, 10, &has_date, &ev.announced_date, &ev.bad_column);
        read_nullable_int(stmt, 11, &has_date, &ev.payment_date, &ev.bad_column);
        copy_text(stmt, 12, ev.target_market, sizeof(ev.target_market));
        copy_text(stmt, 13, ev.target_ticker, sizeof(ev.target_ticker));
        copy_text(stmt, 14, ev.currency, sizeof(ev.currency));
        if (!event_list_push(out, &ev)) {
            sqlite3_finalize(stmt);
            return false;
        }
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

/* ---- deciding what one event does to one position ------------------------ */

typedef struct {
    const char *status;
    bool needs_review;
    char note[CA_NOTE_MAXLEN];
    bool change_position; /* write positions at all */
    bool is_conversion;
    int64_t shares_after;          /* old ticker */
    int64_t new_shares;            /* conversion: target shares received */
    int64_t target_shares_after;   /* conversion: target position after merging */
    int64_t frac_e12;
    int64_t avg_after;             /* resulting position */
    int64_t cost_after;            /* resulting position, shares x avg_after */
    int64_t cash_per_share_e12;
    int64_t cash_entitlement;
    bool has_indicative;
    int64_t indicative_entitlement;
} ca_outcome_t;

static void outcome_unhandled(ca_outcome_t *o, const char *status, const char *note) {
    o->status = status;
    o->needs_review = true;
    o->change_position = false;
    snprintf(o->note, sizeof(o->note), "%s", note);
}

static bool type_is(const ca_event_t *ev, const char *t) { return strcmp(ev->action_type, t) == 0; }

/* Rules a, b and c. */
static void decide_dividend(const ca_event_t *ev, int64_t shares, int64_t avg, int64_t cost_before,
                            ca_outcome_t *o) {
    bool combined = type_is(ev, "cash_and_stock_dividend");
    bool cash_required = combined || type_is(ev, "cash_dividend");
    bool stock_required = combined || type_is(ev, "stock_dividend");
    bool cash_missing = cash_required && !ev->has_cash;
    bool stock_missing = stock_required && !ev->has_stock;
    /* A part this type does not require, left empty, is simply absent
     * (e.g. stock_dividend_ratio on a cash_dividend row). */
    int64_t cash_e12 = ev->has_cash ? ev->cash_e12 : 0;
    int64_t stock_e12 = ev->has_stock ? ev->stock_e12 : 0;
    if (cash_e12 < 0 || stock_e12 < 0) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "negative dividend amount or ratio");
        return;
    }
    if (cash_e12 == 0 && stock_e12 == 0) {
        if (cash_missing || stock_missing) {
            outcome_unhandled(o, CA_STATUS_UNHANDLED_MISSING_FIELD,
                              cash_missing && stock_missing ? "cash_dividend and stock_dividend_ratio are empty"
                              : cash_missing               ? "cash_dividend is empty"
                                                           : "stock_dividend_ratio is empty");
        } else {
            /* Rows like this (stock_dividend with ratio 0 and no cash) look
             * like ex-right events of a kind not modelled here, e.g. a
             * rights offering; nothing is applied and the row is flagged. */
            outcome_unhandled(o, CA_STATUS_UNHANDLED_ZERO_ENTITLEMENT,
                              "event carries no cash and no shares; not modelled (possibly a rights issue)");
        }
        return;
    }

    int64_t added = 0;
    if (!corporate_actions_cash_amount(shares, cash_e12, &o->cash_entitlement) ||
        !corporate_actions_scale_shares(shares, stock_e12, &added, &o->frac_e12) ||
        !money_add(shares, added, &o->shares_after)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "entitlement overflows");
        return;
    }
    o->cash_per_share_e12 = cash_e12;
    if (added > 0) {
        if (!portfolio_average_cost_from_total(cost_before, o->shares_after, &o->avg_after)) {
            outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "average cost overflows");
            return;
        }
    } else {
        o->avg_after = avg;
    }
    if (ev->has_indicative && cash_e12 > 0) {
        if (!corporate_actions_cash_amount(shares, ev->indicative_e12 < 0 ? 0 : ev->indicative_e12,
                                           &o->indicative_entitlement)) {
            outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "indicative entitlement overflows");
            return;
        }
        o->has_indicative = true;
    }
    o->change_position = added > 0;
    if (cash_missing || stock_missing) {
        o->status = CA_STATUS_PARTIAL_MISSING_FIELD;
        o->needs_review = true;
        snprintf(o->note, sizeof(o->note), "%s",
                 cash_missing ? "cash_dividend is empty: only the stock part was applied"
                              : "stock_dividend_ratio is empty: only the cash part was applied");
    } else {
        o->status = CA_STATUS_APPLIED;
    }
}

/* Rule d. */
static void decide_reduction(const ca_event_t *ev, int64_t shares, int64_t cost_before, ca_outcome_t *o) {
    bool is_par_change = type_is(ev, "par_value_change");
    if (!ev->has_exchange) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_MISSING_FIELD, "share_exchange_ratio is empty");
        return;
    }
    if (!ev->has_cash_return && !is_par_change) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_MISSING_FIELD, "cash_return_per_share is empty");
        return;
    }
    int64_t cash_return_e12 = ev->has_cash_return ? ev->cash_return_e12 : 0;
    if (ev->exchange_e12 <= 0 || cash_return_e12 < 0) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "share_exchange_ratio <= 0 or negative cash return");
        return;
    }
    if (!corporate_actions_scale_shares(shares, ev->exchange_e12, &o->shares_after, &o->frac_e12) ||
        !corporate_actions_cash_amount(shares, cash_return_e12, &o->cash_entitlement)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "share or cash amount overflows");
        return;
    }
    if (o->shares_after == 0) {
        /* The whole position would become a fraction. Booking its cost as
         * a loss would create realized P&L, so nothing is done. */
        o->cash_entitlement = 0;
        outcome_unhandled(o, CA_STATUS_UNHANDLED_POSITION_WOULD_VANISH,
                          "the position rounds down to 0 new shares; not applied");
        return;
    }
    int64_t cost_target;
    if (!money_sub(cost_before, o->cash_entitlement, &cost_target)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "cost overflows");
        return;
    }
    if (cost_target < 0) {
        o->cash_entitlement = 0;
        outcome_unhandled(o, CA_STATUS_UNHANDLED_NEGATIVE_COST,
                          "returned cash exceeds the position's cost; not applied");
        return;
    }
    if (!portfolio_average_cost_from_total(cost_target, o->shares_after, &o->avg_after)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "average cost overflows");
        return;
    }
    o->cash_per_share_e12 = cash_return_e12;
    o->change_position = true;
    o->status = CA_STATUS_APPLIED;
}

/* True if the bank has a usable price for ticker/market on or after
 * from_date, i.e. a converted position could be valued and sold. */
static bool has_prices_from(sqlite3 *db, const char *ticker, const char *market, int64_t from_date, bool *out) {
    const char *sql =
        "SELECT 1 FROM market_daily_bars WHERE ticker = ? AND market = ? AND trade_date >= ? "
        "AND COALESCE(vwap, close) IS NOT NULL LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, from_date);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    *out = (rc == SQLITE_ROW);
    return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

/* Rule e. Returns false only on a DB error. */
static bool decide_conversion(sqlite3 *db, const char *account_id, const ca_event_t *ev, int64_t shares,
                              int64_t cost_before, ca_outcome_t *o) {
    o->is_conversion = true;
    if (!ev->has_exchange || ev->target_ticker[0] == '\0' || ev->target_market[0] == '\0') {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_MISSING_FIELD,
                          "share_exchange_ratio, target_market or target_ticker is empty");
        return true;
    }
    if (ev->exchange_e12 <= 0 ||
        (strcmp(ev->target_ticker, ev->ticker) == 0 && strcmp(ev->target_market, ev->market) == 0)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "share_exchange_ratio <= 0 or target equals source");
        return true;
    }
    bool priced = false;
    if (!has_prices_from(db, ev->target_ticker, ev->target_market, ev->ex_date, &priced)) return false;
    if (!priced) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_NO_TARGET_PRICES,
                          "the bank has no prices for the conversion target on or after ex_date");
        return true;
    }
    if (!corporate_actions_scale_shares(shares, ev->exchange_e12, &o->new_shares, &o->frac_e12)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "share amount overflows");
        return true;
    }
    if (o->new_shares == 0) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_POSITION_WOULD_VANISH,
                          "the position rounds down to 0 new shares; not applied");
        return true;
    }
    position_t target;
    portfolio_result_t prc = portfolio_get(db, account_id, ev->target_ticker, ev->target_market, &target);
    if (prc == PORTFOLIO_ERR_DB) return false;
    int64_t target_cost = 0, combined_cost = 0;
    if (!money_mul_shares_price(target.shares, target.average_cost_scaled, &target_cost) ||
        !money_add(target_cost, cost_before, &combined_cost) ||
        !money_add(target.shares, o->new_shares, &o->target_shares_after) ||
        !portfolio_average_cost_from_total(combined_cost, o->target_shares_after, &o->avg_after)) {
        outcome_unhandled(o, CA_STATUS_UNHANDLED_INVALID_VALUE, "cost overflows");
        return true;
    }
    o->shares_after = 0;
    o->change_position = true;
    o->status = CA_STATUS_APPLIED;
    return true;
}

/* ---- writing ------------------------------------------------------------- */

static bool upsert_position(sqlite3 *db, const char *account_id, const char *ticker, const char *market,
                            int64_t shares, int64_t avg, int64_t now) {
    const char *sql =
        "INSERT INTO positions (account_id, ticker, market, shares, average_cost, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?) ON CONFLICT(account_id, ticker, market) DO UPDATE SET "
        "shares = excluded.shares, average_cost = excluded.average_cost, updated_at = excluded.updated_at;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, shares);
    sqlite3_bind_int64(stmt, 5, avg);
    sqlite3_bind_int64(stmt, 6, now);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

static bool insert_ledger_row(sqlite3 *db, const char *account_id, const ca_event_t *ev, int64_t settlement_date,
                              int64_t shares_held, int64_t avg_before, int64_t cost_before, const ca_outcome_t *o,
                              int64_t now) {
    const char *sql =
        "INSERT INTO corporate_action_ledger (account_id, event_id, ticker, market, action_type, ex_date, "
        "applied_on, status, needs_review, note, shares_held, shares_after, new_ticker, new_market, new_shares, "
        "fractional_shares_dropped_e12, average_cost_before, average_cost_after, cost_basis_before, "
        "cost_basis_after, cash_per_share_e12, cash_entitlement, indicative_cash_entitlement, "
        "final_amount_announced_date, payment_date, cash_credited, paid_on, created_at) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,0,NULL,?);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    /* Unhandled rows record the holding and change nothing. */
    bool applied = strcmp(o->status, CA_STATUS_APPLIED) == 0 || strcmp(o->status, CA_STATUS_PARTIAL_MISSING_FIELD) == 0;
    int i = 1;
    sqlite3_bind_text(stmt, i++, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, i++, ev->event_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, i++, ev->ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, i++, ev->market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, i++, ev->action_type, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, i++, ev->ex_date);
    sqlite3_bind_int64(stmt, i++, settlement_date);
    sqlite3_bind_text(stmt, i++, o->status, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, i++, o->needs_review ? 1 : 0);
    bind_text_or_null(stmt, i++, o->note);
    sqlite3_bind_int64(stmt, i++, shares_held);
    sqlite3_bind_int64(stmt, i++, applied ? o->shares_after : shares_held);
    bind_text_or_null(stmt, i++, (o->is_conversion && applied) ? ev->target_ticker : NULL);
    bind_text_or_null(stmt, i++, (o->is_conversion && applied) ? ev->target_market : NULL);
    sqlite3_bind_int64(stmt, i++, applied ? o->new_shares : 0);
    sqlite3_bind_int64(stmt, i++, applied ? o->frac_e12 : 0);
    sqlite3_bind_int64(stmt, i++, avg_before);
    sqlite3_bind_int64(stmt, i++, applied ? o->avg_after : avg_before);
    sqlite3_bind_int64(stmt, i++, cost_before);
    sqlite3_bind_int64(stmt, i++, applied ? o->cost_after : cost_before);
    sqlite3_bind_int64(stmt, i++, applied ? o->cash_per_share_e12 : 0);
    sqlite3_bind_int64(stmt, i++, applied ? o->cash_entitlement : 0);
    if (applied && o->has_indicative) {
        sqlite3_bind_int64(stmt, i++, o->indicative_entitlement);
    } else {
        sqlite3_bind_null(stmt, i++);
    }
    bind_date_or_null(stmt, i++, (applied && o->has_indicative) ? ev->announced_date : 0);
    bind_date_or_null(stmt, i++, ev->payment_date);
    sqlite3_bind_int64(stmt, i++, now);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

static bool ledger_row_exists(sqlite3 *db, const char *account_id, const char *event_id, bool *exists) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM corporate_action_ledger WHERE account_id = ? AND event_id = ?;", -1,
                           &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, event_id, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    *exists = (rc == SQLITE_ROW);
    return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

/* Applies one event to one account in one transaction: the ledger row
 * and the position change commit together or not at all. An event the
 * account did not hold leaves no trace. *max_bar_date is filled lazily
 * (0 = not yet known) because finding it scans the bars table. */
static ca_result_t apply_one(sqlite3 *db, const char *account_id, const ca_event_t *ev, int64_t settlement_date,
                             int64_t *max_bar_date, ca_run_stats_t *stats) {
    stats->events_evaluated++;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) return CA_ERR_DB;

    bool exists = false;
    if (!ledger_row_exists(db, account_id, ev->event_id, &exists)) return rollback_and(db, CA_ERR_DB);
    if (exists) return rollback_and(db, CA_OK); /* applied by an earlier run */

    position_t pos;
    portfolio_result_t prc = portfolio_get(db, account_id, ev->ticker, ev->market, &pos);
    if (prc == PORTFOLIO_ERR_DB) return rollback_and(db, CA_ERR_DB);
    if (prc != PORTFOLIO_OK || pos.shares <= 0) return rollback_and(db, CA_OK); /* not entitled */

    int64_t shares = pos.shares;
    int64_t avg = pos.average_cost_scaled;
    int64_t cost_before = 0;
    ca_outcome_t o;
    memset(&o, 0, sizeof(o));
    o.shares_after = shares;
    o.avg_after = avg;

    if (!money_mul_shares_price(shares, avg, &cost_before)) {
        outcome_unhandled(&o, CA_STATUS_UNHANDLED_INVALID_VALUE, "cost basis overflows");
    } else if (ev->bad_column) {
        outcome_unhandled(&o, CA_STATUS_UNHANDLED_INVALID_VALUE, "a numeric column is not an integer");
    } else if (ev->currency[0] != '\0' && strcmp(ev->currency, "NTD") != 0) {
        outcome_unhandled(&o, CA_STATUS_UNHANDLED_INVALID_VALUE, "currency is not NTD");
    } else if (type_is(ev, "cash_dividend") || type_is(ev, "stock_dividend") ||
               type_is(ev, "cash_and_stock_dividend")) {
        decide_dividend(ev, shares, avg, cost_before, &o);
    } else if (type_is(ev, "capital_reduction") || type_is(ev, "par_value_change")) {
        decide_reduction(ev, shares, cost_before, &o);
    } else if (type_is(ev, "share_conversion")) {
        if (!decide_conversion(db, account_id, ev, shares, cost_before, &o)) return rollback_and(db, CA_ERR_DB);
    } else {
        outcome_unhandled(&o, CA_STATUS_UNHANDLED_UNKNOWN_TYPE, "action_type is not handled by the bank");
    }

    int64_t resulting_shares = o.is_conversion ? o.target_shares_after : o.shares_after;
    if (o.change_position && !money_mul_shares_price(resulting_shares, o.avg_after, &o.cost_after)) {
        return rollback_and(db, CA_ERR_DB);
    }
    if (!o.change_position) o.cost_after = cost_before;

    /* Cash that can never arrive is worth a look; cash due after the data
     * ends is expected (README rule 3) and only noted. */
    if (o.cash_entitlement > 0) {
        const char *cash_note = NULL;
        if (ev->payment_date == 0) {
            o.needs_review = true;
            cash_note = "payment_date is empty: the receivable is never credited";
        } else {
            if (*max_bar_date == 0 &&
                !query_int64(db, "SELECT MAX(trade_date) FROM market_daily_bars;", NULL, NULL, 0, max_bar_date)) {
                return rollback_and(db, CA_ERR_DB);
            }
            if (ev->payment_date > *max_bar_date) {
                cash_note = "payment_date is after the last market-data date: not credited in the study period";
            }
        }
        if (cash_note) {
            size_t used = strlen(o.note);
            snprintf(o.note + used, sizeof(o.note) - used, "%s%s", used ? "; " : "", cash_note);
        }
    }

    int64_t now = (int64_t)time(NULL);
    if (o.change_position) {
        if (o.is_conversion) {
            if (!upsert_position(db, account_id, ev->ticker, ev->market, 0, 0, now) ||
                !upsert_position(db, account_id, ev->target_ticker, ev->target_market, o.target_shares_after,
                                 o.avg_after, now)) {
                return rollback_and(db, CA_ERR_DB);
            }
        } else if (!upsert_position(db, account_id, ev->ticker, ev->market, o.shares_after, o.avg_after, now)) {
            return rollback_and(db, CA_ERR_DB);
        }
    }
    if (!insert_ledger_row(db, account_id, ev, settlement_date, shares, avg, cost_before, &o, now)) {
        return rollback_and(db, CA_ERR_DB);
    }
    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) return rollback_and(db, CA_ERR_DB);

    stats->events_recorded++;
    if (o.needs_review) {
        stats->events_flagged++;
        fprintf(stderr,
                "[corporate_actions] NEEDS REVIEW account=%s event=%s %s %s:%s ex_date=%lld shares_held=%lld "
                "status=%s: %s\n",
                account_id, ev->event_id, ev->action_type, ev->market, ev->ticker, (long long)ev->ex_date,
                (long long)shares, o.status, o.note);
    }
    return CA_OK;
}

/* Credits every receivable of account_id that is due by settlement_date
 * and whose payment date is within the bank's market data. One
 * transaction per payment; the paid_on IS NULL guard makes a repeat a
 * no-op. */
static ca_result_t credit_due_payments(sqlite3 *db, const char *account_id, const char *market,
                                       int64_t settlement_date, int64_t *max_bar_date, ca_run_stats_t *stats) {
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT event_id FROM corporate_action_ledger WHERE account_id = ? AND paid_on IS NULL "
             "AND cash_entitlement > cash_credited AND payment_date IS NOT NULL AND payment_date <= ?%s "
             "ORDER BY payment_date, ex_date, event_id;",
             market ? " AND market = ?" : "");
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return CA_ERR_DB;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, settlement_date);
    if (market) sqlite3_bind_text(stmt, 3, market, -1, SQLITE_TRANSIENT);
    char (*ids)[CA_EVENT_ID_MAXLEN] = NULL;
    int n = 0, cap = 0, rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n == cap) {
            int new_cap = cap ? cap * 2 : 8;
            char (*grown)[CA_EVENT_ID_MAXLEN] = realloc(ids, (size_t)new_cap * CA_EVENT_ID_MAXLEN);
            if (!grown) {
                free(ids);
                sqlite3_finalize(stmt);
                return CA_ERR_DB;
            }
            ids = grown;
            cap = new_cap;
        }
        copy_text(stmt, 0, ids[n], CA_EVENT_ID_MAXLEN);
        n++;
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        free(ids);
        return CA_ERR_DB;
    }
    if (n > 0 && *max_bar_date == 0 &&
        !query_int64(db, "SELECT MAX(trade_date) FROM market_daily_bars;", NULL, NULL, 0, max_bar_date)) {
        free(ids);
        return CA_ERR_DB;
    }

    ca_result_t result = CA_OK;
    for (int i = 0; i < n && result == CA_OK; i++) {
        if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
            result = CA_ERR_DB;
            break;
        }
        /* Re-read inside the write lock. */
        const char *sel =
            "SELECT cash_entitlement - cash_credited, payment_date FROM corporate_action_ledger "
            "WHERE account_id = ? AND event_id = ? AND paid_on IS NULL;";
        sqlite3_stmt *s = NULL;
        if (sqlite3_prepare_v2(db, sel, -1, &s, NULL) != SQLITE_OK) {
            result = rollback_and(db, CA_ERR_DB);
            break;
        }
        sqlite3_bind_text(s, 1, account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, ids[i], -1, SQLITE_TRANSIENT);
        int src = sqlite3_step(s);
        int64_t amount = (src == SQLITE_ROW) ? sqlite3_column_int64(s, 0) : 0;
        int64_t payment_date = (src == SQLITE_ROW) ? sqlite3_column_int64(s, 1) : 0;
        sqlite3_finalize(s);
        if (src != SQLITE_ROW && src != SQLITE_DONE) {
            result = rollback_and(db, CA_ERR_DB);
            break;
        }
        /* A payment date after the last market-data date is never
         * credited (README rule 3: not within the study period). */
        if (src == SQLITE_DONE || amount <= 0 || payment_date > *max_bar_date) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            continue;
        }
        int64_t cash = 0, new_cash = 0;
        if (!query_int64(db, "SELECT cash_balance FROM accounts WHERE account_id = ?;", account_id, NULL, 0, &cash) ||
            !money_add(cash, amount, &new_cash)) {
            result = rollback_and(db, CA_ERR_DB);
            break;
        }
        sqlite3_stmt *u = NULL;
        bool ok = sqlite3_prepare_v2(db, "UPDATE accounts SET cash_balance = ? WHERE account_id = ?;", -1, &u,
                                     NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(u, 1, new_cash);
            sqlite3_bind_text(u, 2, account_id, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(u) == SQLITE_DONE;
        }
        sqlite3_finalize(u);
        u = NULL;
        if (ok) {
            ok = sqlite3_prepare_v2(db,
                                    "UPDATE corporate_action_ledger SET cash_credited = cash_entitlement, paid_on = ? "
                                    "WHERE account_id = ? AND event_id = ? AND paid_on IS NULL;",
                                    -1, &u, NULL) == SQLITE_OK;
        }
        if (ok) {
            sqlite3_bind_int64(u, 1, settlement_date);
            sqlite3_bind_text(u, 2, account_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(u, 3, ids[i], -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(u) == SQLITE_DONE && sqlite3_changes(db) == 1;
        }
        sqlite3_finalize(u);
        if (!ok || sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
            result = rollback_and(db, CA_ERR_DB);
            break;
        }
        stats->payments_credited++;
    }
    free(ids);
    return result;
}

/* ---- progress ------------------------------------------------------------ */

#define CA_MAX_MARKETS 16

typedef struct {
    char market[MARKET_MAXLEN];
    bool has_row;
    int64_t start;    /* events with ex_date <= start are not evaluated */
    int64_t baseline; /* for a new row: where tracking starts */
} market_progress_t;

/* Markets to process: those that have events at all, limited to
 * `market` if given. When the corporate_actions table is empty, nothing
 * is processed and no progress is recorded, so seeding the table later
 * does not find progress that silently skipped its events. */
static bool load_markets(sqlite3 *db, const char *market, market_progress_t *out, int *n_out) {
    *n_out = 0;
    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT DISTINCT market FROM corporate_actions%s ORDER BY market;",
             market ? " WHERE market = ?" : "");
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    if (market) sqlite3_bind_text(stmt, 1, market, -1, SQLITE_TRANSIENT);
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && *n_out < CA_MAX_MARKETS) {
        memset(&out[*n_out], 0, sizeof(out[*n_out]));
        copy_text(stmt, 0, out[*n_out].market, sizeof(out[*n_out].market));
        (*n_out)++;
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static bool load_progress(sqlite3 *db, const char *account_id, market_progress_t *m) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT last_applied_date FROM corporate_action_progress WHERE account_id = ? AND market = ?;",
                           -1, &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, m->market, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        m->has_row = true;
        m->start = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return false;
    if (m->has_row) return true;

    /* No row yet. Holdings have not changed since the last date one of
     * this account's orders was decided, so events after that date can be
     * applied to today's positions; events on or before it cannot (the
     * fills of that day already moved the positions). A brand-new account
     * has no decided order, so its baseline is 0. */
    if (!query_int64(db,
                     "SELECT MAX(settlement_date) FROM orders WHERE account_id = ? AND status <> 'PENDING';",
                     account_id, NULL, 0, &m->baseline)) {
        return false;
    }
    m->start = m->baseline;
    return true;
}

static bool save_progress(sqlite3 *db, const char *account_id, const market_progress_t *m, int64_t settlement_date) {
    int64_t now = (int64_t)time(NULL);
    sqlite3_stmt *stmt = NULL;
    if (!m->has_row) {
        if (sqlite3_prepare_v2(db,
                               "INSERT OR IGNORE INTO corporate_action_progress (account_id, market, last_applied_date, "
                               "tracking_started_after, updated_at) VALUES (?, ?, ?, ?, ?);",
                               -1, &stmt, NULL) != SQLITE_OK) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, m->market, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 3, settlement_date > m->baseline ? settlement_date : m->baseline);
        sqlite3_bind_int64(stmt, 4, m->baseline);
        sqlite3_bind_int64(stmt, 5, now);
        if (m->baseline > 0) {
            fprintf(stderr,
                    "[corporate_actions] account=%s market=%s: no corporate-action progress but orders were already "
                    "settled through %lld; corporate actions with ex_date <= %lld are NOT applied to this account\n",
                    account_id, m->market, (long long)m->baseline, (long long)m->baseline);
        }
    } else {
        /* Never moves backwards: settling an earlier date again must not
         * re-open a window that was already evaluated. */
        if (sqlite3_prepare_v2(db,
                               "UPDATE corporate_action_progress SET last_applied_date = ?, updated_at = ? "
                               "WHERE account_id = ? AND market = ? AND last_applied_date < ?;",
                               -1, &stmt, NULL) != SQLITE_OK) {
            return false;
        }
        sqlite3_bind_int64(stmt, 1, settlement_date);
        sqlite3_bind_int64(stmt, 2, now);
        sqlite3_bind_text(stmt, 3, account_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, m->market, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, settlement_date);
    }
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

/* ---- per-account run ----------------------------------------------------- */

static ca_result_t apply_for_account(sqlite3 *db, const char *market, const char *account_id,
                                     int64_t settlement_date, int64_t *max_bar_date, ca_run_stats_t *stats) {
    market_progress_t markets[CA_MAX_MARKETS];
    int n_markets = 0;
    if (!load_markets(db, market, markets, &n_markets)) return CA_ERR_DB;
    if (n_markets == 0) return CA_OK;

    int64_t min_start = INT64_MAX;
    for (int i = 0; i < n_markets; i++) {
        if (!load_progress(db, account_id, &markets[i])) return CA_ERR_DB;
        if (markets[i].start < min_start) min_start = markets[i].start;
    }

    /* All selected markets' events in one date-ordered pass: a TPEX ->
     * TWSE share conversion must land before a later TWSE event in the
     * same catch-up window. */
    event_list_t events = {NULL, 0, 0};
    ca_result_t result = CA_OK;
    if (min_start < settlement_date && !load_events(db, market, min_start, settlement_date, &events)) {
        result = CA_ERR_DB;
    }
    for (int i = 0; result == CA_OK && i < events.count; i++) {
        const ca_event_t *ev = &events.items[i];
        const market_progress_t *mp = NULL;
        for (int k = 0; k < n_markets; k++) {
            if (strcmp(markets[k].market, ev->market) == 0) mp = &markets[k];
        }
        if (mp == NULL || ev->ex_date <= mp->start) continue;
        result = apply_one(db, account_id, ev, settlement_date, max_bar_date, stats);
    }
    free(events.items);
    if (result != CA_OK) return result;

    /* Progress is saved only after every event of the window is applied.
     * A crash in between re-runs the window; each applied event is then
     * skipped by its ledger row, and holdings are the same because the
     * broker has not filled any of this date's orders yet. */
    for (int i = 0; i < n_markets; i++) {
        if (!save_progress(db, account_id, &markets[i], settlement_date)) return CA_ERR_DB;
    }
    return credit_due_payments(db, account_id, market, settlement_date, max_bar_date, stats);
}

ca_result_t corporate_actions_apply(sqlite3 *db, const char *market, const char *account_id,
                                    int64_t settlement_date, ca_run_stats_t *stats) {
    if (!db || settlement_date <= 0) return CA_ERR_INVALID_ARGUMENT;
    ca_run_stats_t local;
    memset(&local, 0, sizeof(local));
    if (!stats) stats = &local;
    memset(stats, 0, sizeof(*stats));
    int64_t max_bar_date = 0;

    if (account_id) {
        /* An id that matches no account selects nothing, as in the broker. */
        int64_t exists = 0;
        if (!query_int64(db, "SELECT COUNT(*) FROM accounts WHERE account_id = ?;", account_id, NULL, 0, &exists)) {
            return CA_ERR_DB;
        }
        if (exists == 0) return CA_OK;
        return apply_for_account(db, market, account_id, settlement_date, &max_bar_date, stats);
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT account_id FROM accounts ORDER BY account_id;", -1, &stmt, NULL) != SQLITE_OK) {
        return CA_ERR_DB;
    }
    char (*ids)[ACCOUNT_ID_MAXLEN] = NULL;
    int n = 0, cap = 0, rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n == cap) {
            int new_cap = cap ? cap * 2 : 16;
            char (*grown)[ACCOUNT_ID_MAXLEN] = realloc(ids, (size_t)new_cap * ACCOUNT_ID_MAXLEN);
            if (!grown) {
                free(ids);
                sqlite3_finalize(stmt);
                return CA_ERR_DB;
            }
            ids = grown;
            cap = new_cap;
        }
        copy_text(stmt, 0, ids[n], ACCOUNT_ID_MAXLEN);
        n++;
    }
    sqlite3_finalize(stmt);
    ca_result_t result = (rc == SQLITE_DONE) ? CA_OK : CA_ERR_DB;
    for (int i = 0; result == CA_OK && i < n; i++) {
        result = apply_for_account(db, market, ids[i], settlement_date, &max_bar_date, stats);
    }
    free(ids);
    return result;
}

/* ---- reading ------------------------------------------------------------- */

bool corporate_actions_last_applied_date(sqlite3 *db, const char *account_id, const char *market,
                                         int64_t *out_date) {
    return query_int64(db,
                       "SELECT last_applied_date FROM corporate_action_progress WHERE account_id = ? AND market = ?;",
                       account_id, market, 0, out_date);
}

#define LEDGER_COLUMNS                                                                                   \
    "l.account_id, l.event_id, l.ticker, l.market, l.action_type, l.ex_date, l.applied_on, l.status, "   \
    "l.needs_review, l.note, l.shares_held, l.shares_after, l.new_ticker, l.new_market, l.new_shares, "  \
    "l.fractional_shares_dropped_e12, l.average_cost_before, l.average_cost_after, l.cost_basis_before, " \
    "l.cost_basis_after, l.cash_per_share_e12, l.cash_entitlement, l.indicative_cash_entitlement, "      \
    "l.final_amount_announced_date, l.payment_date, l.cash_credited, l.paid_on"

static void row_to_entry(sqlite3_stmt *stmt, ca_ledger_entry_t *e) {
    memset(e, 0, sizeof(*e));
    copy_text(stmt, 0, e->account_id, sizeof(e->account_id));
    copy_text(stmt, 1, e->event_id, sizeof(e->event_id));
    copy_text(stmt, 2, e->ticker, sizeof(e->ticker));
    copy_text(stmt, 3, e->market, sizeof(e->market));
    copy_text(stmt, 4, e->action_type, sizeof(e->action_type));
    e->ex_date = sqlite3_column_int64(stmt, 5);
    e->applied_on = sqlite3_column_int64(stmt, 6);
    copy_text(stmt, 7, e->status, sizeof(e->status));
    e->needs_review = sqlite3_column_int(stmt, 8) != 0;
    copy_text(stmt, 9, e->note, sizeof(e->note));
    e->shares_held = sqlite3_column_int64(stmt, 10);
    e->shares_after = sqlite3_column_int64(stmt, 11);
    copy_text(stmt, 12, e->new_ticker, sizeof(e->new_ticker));
    copy_text(stmt, 13, e->new_market, sizeof(e->new_market));
    e->new_shares = sqlite3_column_int64(stmt, 14);
    e->fractional_shares_dropped_e12 = sqlite3_column_int64(stmt, 15);
    e->average_cost_before_scaled = sqlite3_column_int64(stmt, 16);
    e->average_cost_after_scaled = sqlite3_column_int64(stmt, 17);
    e->cost_basis_before_scaled = sqlite3_column_int64(stmt, 18);
    e->cost_basis_after_scaled = sqlite3_column_int64(stmt, 19);
    e->cash_per_share_e12 = sqlite3_column_int64(stmt, 20);
    e->cash_entitlement_scaled = sqlite3_column_int64(stmt, 21);
    e->has_indicative = sqlite3_column_type(stmt, 22) != SQLITE_NULL;
    e->indicative_cash_entitlement_scaled = sqlite3_column_int64(stmt, 22);
    e->final_amount_announced_date = sqlite3_column_int64(stmt, 23);
    e->payment_date = sqlite3_column_int64(stmt, 24);
    e->cash_credited_scaled = sqlite3_column_int64(stmt, 25);
    e->paid_on = sqlite3_column_int64(stmt, 26);
}

static bool list_rows(sqlite3 *db, const char *sql, const char *account_id, bool agent_view, ca_ledger_entry_t *out,
                      int max_out, int *num_out) {
    *num_out = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);
    int rc, count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && count < max_out) {
        ca_ledger_entry_t *e = &out[count++];
        row_to_entry(stmt, e);
        if (agent_view) {
            int64_t last_applied = sqlite3_column_int64(stmt, 27);
            /* The final amount of these dividends was published after the
             * ex-date; until the account has settled a day after that
             * announcement, show the amount that was known on the
             * ex-date. A missing announcement date keeps it indicative. */
            bool final_public = e->final_amount_announced_date > 0 && last_applied > e->final_amount_announced_date;
            if (e->has_indicative && e->paid_on == 0 && !final_public) {
                e->cash_entitlement_scaled = e->indicative_cash_entitlement_scaled;
                e->amount_is_indicative = true;
            }
            /* Internal bookkeeping fields the agent does not need. */
            e->has_indicative = false;
            e->indicative_cash_entitlement_scaled = 0;
            e->final_amount_announced_date = 0;
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return false;
    *num_out = count;
    return true;
}

bool corporate_actions_list_ledger(sqlite3 *db, const char *account_id, ca_ledger_entry_t *out, int max_out,
                                   int *num_out) {
    return list_rows(db,
                     "SELECT " LEDGER_COLUMNS " FROM corporate_action_ledger l WHERE l.account_id = ? "
                     "ORDER BY l.ex_date, l.event_id;",
                     account_id, false, out, max_out, num_out);
}

/* The join keeps out any row whose ex_date is after the date this
 * account has been settled through for that market -- by construction no
 * such row exists, but the agent-facing read does not rely on that. */
#define AGENT_VIEW_SQL                                                                     \
    "SELECT " LEDGER_COLUMNS ", p.last_applied_date FROM corporate_action_ledger l "       \
    "JOIN corporate_action_progress p ON p.account_id = l.account_id AND p.market = l.market " \
    "WHERE l.account_id = ? AND l.ex_date <= p.last_applied_date ORDER BY l.ex_date, l.event_id;"

bool corporate_actions_list_for_agent(sqlite3 *db, const char *account_id, ca_ledger_entry_t *out, int max_out,
                                      int *num_out) {
    return list_rows(db, AGENT_VIEW_SQL, account_id, true, out, max_out, num_out);
}

bool corporate_actions_cash_receivable(sqlite3 *db, const char *account_id, int64_t *out_scaled) {
    *out_scaled = 0;
    /* Same rows and amounts as the agent view, so the summary and the
     * ledger endpoint can never disagree. At most one row per event. */
    int64_t n_rows = 0;
    if (!query_int64(db, "SELECT COUNT(*) FROM corporate_action_ledger WHERE account_id = ?;", account_id, NULL, 0,
                     &n_rows)) {
        return false;
    }
    if (n_rows == 0) return true;
    if (n_rows > INT32_MAX / (int64_t)sizeof(ca_ledger_entry_t)) return false;
    ca_ledger_entry_t *rows = (ca_ledger_entry_t *)malloc(sizeof(ca_ledger_entry_t) * (size_t)n_rows);
    if (!rows) return false;
    int n = 0;
    bool ok = corporate_actions_list_for_agent(db, account_id, rows, (int)n_rows, &n);
    int64_t total = 0;
    for (int i = 0; ok && i < n; i++) {
        int64_t open = rows[i].cash_entitlement_scaled - rows[i].cash_credited_scaled;
        if (rows[i].paid_on == 0 && open > 0 && !money_add(total, open, &total)) ok = false;
    }
    free(rows);
    if (ok) *out_scaled = total;
    return ok;
}
