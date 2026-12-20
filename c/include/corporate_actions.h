#ifndef AI_TRADING_CORPORATE_ACTIONS_H
#define AI_TRADING_CORPORATE_ACTIONS_H

#include <stdbool.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"

/*
 * Corporate actions: cash and stock dividends, capital reductions,
 * par-value changes and share conversions, applied to accounts by the
 * broker during settlement.
 *
 * Source: the bank's own copy of the `corporate_actions` table (seeded at
 * startup by apps/bank_server.c from the market database that
 * python/etl/load_corporate_actions.py writes). Per-share amounts and
 * ratios are INTEGER x 10^12 (CA_PER_SHARE_SCALE), exactly the source's
 * DECIMAL(24,12) unscaled value, so 5.000012 TWD per share is exact.
 *
 * When: broker_run_settlement(T) calls corporate_actions_apply() for the
 * accounts (and market) it settles, AFTER its capacity check and BEFORE
 * any of T's orders is filled. At that moment positions are the holdings
 * at the end of the previous trading day, i.e. exactly who is entitled on
 * an ex-date of T. A position bought by an order filled on T is therefore
 * not entitled; a position sold by an order filled on T is.
 *
 * Which events: for each (account, market) the table
 * corporate_action_progress remembers the last settlement date up to
 * which events were evaluated. A run for T evaluates every event with
 * last < ex_date <= T, in date order (so a runner that skipped dates is
 * caught up; holdings cannot have changed on the skipped dates because
 * no fills happened on them), then credits every receivable whose
 * payment_date <= T. Within one ex-date share conversions go last, so a
 * dividend on the target ticker on the same day is not paid on shares
 * that were not held as that ticker the day before.
 *
 * Idempotency: corporate_action_ledger has PRIMARY KEY (account_id,
 * event_id); applying an event and inserting its ledger row happen in one
 * transaction, and crediting a payment and marking it paid happen in
 * another. Settling the same date twice, or resuming after a crash, never
 * pays or splits twice.
 *
 * An account with no progress row that already has decided orders (a
 * bank database from before this module) starts tracking AFTER its last
 * decided settlement date: events up to and including that date are not
 * applied retroactively, because holdings at that time are no longer
 * known. A line is printed to stderr when this happens.
 *
 * Money and averages (see src/corporate_actions.c for the per-rule
 * comments): cash amounts are truncated to whole New Taiwan dollars per
 * payment; average cost is re-derived from total cost and rounded
 * half-up to 1/MONEY_SCALE TWD, the same rounding as on a buy. No rule
 * touches accounts.realized_pnl.
 */

#define CA_PER_SHARE_SCALE 1000000000000LL /* 10^12 */
#define CA_EVENT_ID_MAXLEN 80
#define CA_ACTION_TYPE_MAXLEN 32
#define CA_STATUS_MAXLEN 40
#define CA_NOTE_MAXLEN 256

/* Ledger status values (corporate_action_ledger.status). Everything but
 * APPLIED has needs_review = 1; APPLIED rows can also have needs_review =
 * 1 when their cash can never be credited (no payment date). */
#define CA_STATUS_APPLIED "APPLIED"
#define CA_STATUS_PARTIAL_MISSING_FIELD "PARTIAL_MISSING_FIELD"
#define CA_STATUS_UNHANDLED_MISSING_FIELD "UNHANDLED_MISSING_FIELD"
#define CA_STATUS_UNHANDLED_ZERO_ENTITLEMENT "UNHANDLED_ZERO_ENTITLEMENT"
#define CA_STATUS_UNHANDLED_NO_TARGET_PRICES "UNHANDLED_NO_TARGET_PRICES"
#define CA_STATUS_UNHANDLED_UNKNOWN_TYPE "UNHANDLED_UNKNOWN_TYPE"
#define CA_STATUS_UNHANDLED_INVALID_VALUE "UNHANDLED_INVALID_VALUE"
#define CA_STATUS_UNHANDLED_POSITION_WOULD_VANISH "UNHANDLED_POSITION_WOULD_VANISH"
#define CA_STATUS_UNHANDLED_NEGATIVE_COST "UNHANDLED_NEGATIVE_COST"

typedef enum {
    CA_OK = 0,
    CA_ERR_DB,
    CA_ERR_INVALID_ARGUMENT
} ca_result_t;

/* Counters for one corporate_actions_apply() call. */
typedef struct {
    int events_evaluated;  /* (account, event) pairs looked at */
    int events_recorded;   /* ledger rows written (account held the stock) */
    int events_flagged;    /* of those, rows with needs_review = 1 */
    int payments_credited; /* receivables turned into cash */
} ca_run_stats_t;

/* One corporate_action_ledger row as the bank stores it. */
typedef struct {
    char account_id[ACCOUNT_ID_MAXLEN];
    char event_id[CA_EVENT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    char action_type[CA_ACTION_TYPE_MAXLEN];
    int64_t ex_date;
    int64_t applied_on;  /* settlement date of the run that recorded it */
    char status[CA_STATUS_MAXLEN];
    bool needs_review;
    char note[CA_NOTE_MAXLEN];
    int64_t shares_held;                   /* old ticker, end of the day before ex_date */
    int64_t shares_after;                  /* old ticker, after the event */
    char new_ticker[TICKER_MAXLEN];        /* share conversion only, else "" */
    char new_market[MARKET_MAXLEN];
    int64_t new_shares;                    /* shares of new_ticker received */
    int64_t fractional_shares_dropped_e12; /* x 10^12 shares */
    int64_t average_cost_before_scaled;
    int64_t average_cost_after_scaled;     /* of the resulting position (new_ticker for a conversion) */
    int64_t cost_basis_before_scaled;      /* shares_held x average_cost_before */
    int64_t cost_basis_after_scaled;       /* resulting shares x average_cost_after (rounding shows here) */
    int64_t cash_per_share_e12;            /* dividend or capital returned per share, 0 if none */
    int64_t cash_entitlement_scaled;       /* whole TWD, x MONEY_SCALE */
    bool has_indicative;                   /* final amount was announced after the ex-date */
    int64_t indicative_cash_entitlement_scaled;
    int64_t final_amount_announced_date;   /* YYYYMMDD, 0 if none */
    int64_t payment_date;                  /* YYYYMMDD, 0 if empty */
    int64_t cash_credited_scaled;
    int64_t paid_on;                       /* settlement date it was credited, 0 if not */
    /* Filled only by the agent view (corporate_actions_list_for_agent):
     * true when cash_entitlement_scaled was replaced by the indicative
     * amount because the final one was not yet public. */
    bool amount_is_indicative;
} ca_ledger_entry_t;

/* Applies due corporate actions for settlement_date. account_id NULL =
 * every account in `accounts`; market NULL = every market (events of all
 * markets are then processed together in date order, which keeps a
 * cross-market share conversion in the right place). stats may be NULL.
 * Returns CA_ERR_DB on a database failure; work committed before it stays
 * committed and is skipped on the retry. */
ca_result_t corporate_actions_apply(sqlite3 *db, const char *market, const char *account_id,
                                    int64_t settlement_date, ca_run_stats_t *stats);

/* The latest settlement date corporate actions were evaluated through
 * for (account_id, market); 0 if never. */
bool corporate_actions_last_applied_date(sqlite3 *db, const char *account_id, const char *market,
                                         int64_t *out_date);

/* Every ledger row of account_id, oldest ex_date first, exactly as
 * stored (final amounts). For research and tests; never for agents. */
bool corporate_actions_list_ledger(sqlite3 *db, const char *account_id, ca_ledger_entry_t *out, int max_out,
                                   int *num_out);

/* The agent-safe view of the same rows: only rows whose ex_date is on or
 * before the account's last applied date for that market, and with the
 * indicative amount in place of the final one while the final one was not
 * yet public (last applied date <= its announcement date). */
bool corporate_actions_list_for_agent(sqlite3 *db, const char *account_id, ca_ledger_entry_t *out, int max_out,
                                      int *num_out);

/* Sum of (entitlement - credited) over the agent view: cash the account
 * is owed but has not received yet. */
bool corporate_actions_cash_receivable(sqlite3 *db, const char *account_id, int64_t *out_scaled);

/* Pure helpers, exposed for tests. */

/* floor(shares x per_share_e12 / 10^12) whole TWD, returned x MONEY_SCALE.
 * Truncation toward zero: Taiwanese issuers pay cash dividends "計算至元
 * 為止，元以下捨去". Requires shares >= 0 and per_share_e12 >= 0. */
bool corporate_actions_cash_amount(int64_t shares, int64_t per_share_e12, int64_t *out_scaled);

/* floor(shares x ratio_e12 / 10^12) shares, and the dropped fraction x
 * 10^12. Requires shares >= 0 and ratio_e12 >= 0. */
bool corporate_actions_scale_shares(int64_t shares, int64_t ratio_e12, int64_t *out_shares,
                                    int64_t *out_fraction_e12);

#endif /* AI_TRADING_CORPORATE_ACTIONS_H */
