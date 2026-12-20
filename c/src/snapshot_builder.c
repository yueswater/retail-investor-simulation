/*
 * snapshot_builder.c -- see snapshot_builder.h for the contract and the
 * point-in-time rule every query in this file has to respect.
 */
#include "snapshot_builder.h"

#include <cjson/cJSON.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backtest_runner.h"
#include "corporate_actions.h"
#include "money.h"

#define SERIES_MAX 61 /* today + 60 earlier bars: enough for a 60-day return */
#define LONGEST_LOOKBACK (SERIES_MAX - 1) /* the 60d column */
#define MAX_POSITIONS 256
#define NAME_MAXLEN 96

/* ---- text buffer ----------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} sb_t;

static void sb_appendf(sb_t *sb, const char *fmt, ...) {
    if (sb->failed) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(ap2);
        sb->failed = 1;
        return;
    }
    size_t need = (size_t)needed;
    if (sb->len + need + 1 > sb->cap) {
        size_t new_cap = (sb->cap == 0 ? 4096 : sb->cap * 2) + need;
        char *grown = (char *)realloc(sb->data, new_cap);
        if (grown == NULL) {
            va_end(ap2);
            sb->failed = 1;
            return;
        }
        sb->data = grown;
        sb->cap = new_cap;
    }
    vsnprintf(sb->data + sb->len, need + 1, fmt, ap2);
    va_end(ap2);
    sb->len += need;
}

/* ---- number formatting ------------------------------------------------------ */

/* 1234567 -> "1,234,567" */
static void fmt_commas(long long v, char *out, size_t out_size) {
    char digits[32];
    unsigned long long mag = v < 0 ? (unsigned long long)(-(v + 1)) + 1ULL : (unsigned long long)v;
    snprintf(digits, sizeof(digits), "%llu", mag);
    size_t n = strlen(digits);
    size_t pos = 0;
    if (v < 0 && pos + 1 < out_size) out[pos++] = '-';
    for (size_t i = 0; i < n && pos + 2 < out_size; i++) {
        out[pos++] = digits[i];
        size_t remaining = n - 1 - i;
        if (remaining > 0 && remaining % 3 == 0) out[pos++] = ',';
    }
    out[pos] = '\0';
}

/* value / unit, rounded half away from zero. Written with / and % so that
 * no intermediate can overflow, even for INT64_MIN / INT64_MAX. */
static int64_t div_round(int64_t value, int64_t unit) {
    int64_t q = value / unit, r = value % unit;
    int64_t half = unit / 2;
    if (r >= half) q++;
    else if (r <= -half) q--;
    return q;
}

/* a + b, clamped to the int64 range instead of overflowing. */
static int64_t sat_add(int64_t a, int64_t b) {
    int64_t out = 0;
    if (money_add(a, b, &out)) return out;
    return b > 0 ? INT64_MAX : INT64_MIN;
}

/* Scaled price / index level -> "1,440.00" (rounded to 2 decimals). */
static const char *fmt_price(int64_t scaled, char *out, size_t out_size) {
    int64_t cents = div_round(scaled, MONEY_SCALE / 100);
    long long whole = (long long)(cents / 100);
    long long frac = (long long)(cents % 100);
    if (frac < 0) frac = -frac;
    char whole_buf[32];
    fmt_commas(whole, whole_buf, sizeof(whole_buf));
    snprintf(out, out_size, "%s%s.%02lld", (cents < 0 && whole == 0) ? "-" : "", whole_buf, frac);
    return out;
}

/* Scaled amount -> "NT$1,440,000" (rounded to whole dollars). */
static const char *fmt_money(int64_t scaled, char *out, size_t out_size) {
    int64_t dollars = div_round(scaled, MONEY_SCALE); /* |dollars| <= 9.3e14: negating is safe */
    char buf[32];
    fmt_commas((long long)(dollars < 0 ? -dollars : dollars), buf, sizeof(buf));
    snprintf(out, out_size, "%sNT$%s", dollars < 0 ? "-" : "", buf);
    return out;
}

/* Same, but with an explicit sign, for P&L figures. */
static const char *fmt_money_signed(int64_t scaled, char *out, size_t out_size) {
    int64_t dollars = div_round(scaled, MONEY_SCALE);
    char buf[32];
    fmt_commas((long long)(dollars < 0 ? -dollars : dollars), buf, sizeof(buf));
    snprintf(out, out_size, "%sNT$%s", scaled < 0 ? "-" : "+", buf);
    return out;
}

/* Per-share amount x 10^12 -> "NT$5.000012". Exact: every decimal the
 * source has is kept, trailing zeros are dropped, and at least two
 * decimals are shown (5 -> "NT$5.00", 1.5 -> "NT$1.50"). Never rounded,
 * because the entitlement is computed from the exact value. */
static const char *fmt_per_share(int64_t e12, char *out, size_t out_size) {
    bool negative = e12 < 0;
    /* |INT64_MIN| does not fit in int64: work in unsigned. */
    uint64_t mag = negative ? (uint64_t)(-(e12 + 1)) + 1u : (uint64_t)e12;
    uint64_t scale = (uint64_t)CA_PER_SHARE_SCALE;
    char whole_buf[32], frac_buf[16];
    fmt_commas((long long)(mag / scale), whole_buf, sizeof(whole_buf));
    snprintf(frac_buf, sizeof(frac_buf), "%012llu", (unsigned long long)(mag % scale));
    size_t n = strlen(frac_buf);
    while (n > 2 && frac_buf[n - 1] == '0') frac_buf[--n] = '\0';
    snprintf(out, out_size, "%sNT$%s.%s", negative ? "-" : "", whole_buf, frac_buf);
    return out;
}

static const char *fmt_pct(bool has, double ratio, char *out, size_t out_size) {
    if (!has) {
        snprintf(out, out_size, "n/a");
    } else {
        snprintf(out, out_size, "%+.2f%%", ratio * 100.0);
    }
    return out;
}

static void fmt_date(int64_t yyyymmdd, char *out, size_t out_size) {
    snprintf(out, out_size, "%04lld-%02lld-%02lld", (long long)(yyyymmdd / 10000),
             (long long)((yyyymmdd / 100) % 100), (long long)(yyyymmdd % 100));
}

/* ---- price series ------------------------------------------------------------ */

typedef struct {
    int n;                      /* bars with a close, newest first */
    int64_t date[SERIES_MAX];
    int64_t close[SERIES_MAX];
    int64_t high[SERIES_MAX];
    int64_t low[SERIES_MAX];
    int64_t volume[SERIES_MAX];
} series_t;

/* Stock bars with trade_date <= as_of, newest first. */
static void load_stock_series(sqlite3 *db, const char *ticker, const char *market, int64_t as_of,
                              series_t *out) {
    out->n = 0;
    const char *sql =
        "SELECT trade_date, close, COALESCE(high, close), COALESCE(low, close), COALESCE(volume, 0) "
        "FROM market_daily_bars WHERE ticker = ? AND market = ? AND trade_date <= ? "
        "AND close IS NOT NULL ORDER BY trade_date DESC LIMIT ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return;
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, as_of);
    sqlite3_bind_int(stmt, 4, SERIES_MAX);
    while (sqlite3_step(stmt) == SQLITE_ROW && out->n < SERIES_MAX) {
        int i = out->n++;
        out->date[i] = sqlite3_column_int64(stmt, 0);
        out->close[i] = sqlite3_column_int64(stmt, 1);
        out->high[i] = sqlite3_column_int64(stmt, 2);
        out->low[i] = sqlite3_column_int64(stmt, 3);
        out->volume[i] = sqlite3_column_int64(stmt, 4);
    }
    sqlite3_finalize(stmt);
}

/* Index closes, newest first. strictly_before selects trade_date < bound
 * (US indices) instead of trade_date <= bound (Taiwan indices). */
static void load_index_series(sqlite3 *db, const char *index_code, int64_t bound, bool strictly_before,
                              series_t *out) {
    out->n = 0;
    const char *sql_le =
        "SELECT trade_date, close FROM market_indices WHERE index_code = ? AND trade_date <= ? "
        "AND close IS NOT NULL ORDER BY trade_date DESC LIMIT ?;";
    const char *sql_lt =
        "SELECT trade_date, close FROM market_indices WHERE index_code = ? AND trade_date < ? "
        "AND close IS NOT NULL ORDER BY trade_date DESC LIMIT ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, strictly_before ? sql_lt : sql_le, -1, &stmt, NULL) != SQLITE_OK) return;
    sqlite3_bind_text(stmt, 1, index_code, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, bound);
    sqlite3_bind_int(stmt, 3, SERIES_MAX);
    while (sqlite3_step(stmt) == SQLITE_ROW && out->n < SERIES_MAX) {
        int i = out->n++;
        out->date[i] = sqlite3_column_int64(stmt, 0);
        out->close[i] = sqlite3_column_int64(stmt, 1);
        out->high[i] = out->low[i] = out->close[i];
        out->volume[i] = 0;
    }
    sqlite3_finalize(stmt);
}

/* Return over the last k bars; false when there is not enough history. */
static bool series_return(const series_t *s, int k, double *out) {
    if (s->n <= k || s->close[k] <= 0) return false;
    *out = (double)s->close[0] / (double)s->close[k] - 1.0;
    return true;
}

static void append_returns(sb_t *sb, const series_t *s) {
    static const int LOOKBACKS[] = {1, 5, 20, 60};
    char buf[24];
    for (size_t i = 0; i < sizeof(LOOKBACKS) / sizeof(LOOKBACKS[0]); i++) {
        double r = 0.0;
        bool has = series_return(s, LOOKBACKS[i], &r);
        sb_appendf(sb, " | %dd %s", LOOKBACKS[i], fmt_pct(has, r, buf, sizeof(buf)));
    }
}

/* ---- indices ---------------------------------------------------------------- */

typedef struct {
    const char *code;
    const char *label;
} index_def_t;

static const index_def_t TW_INDICES[] = {
    {"TWSE:TAIEX", "TAIEX (TWSE weighted index)"},
    {"TPEX:OTC", "TPEx index (OTC market)"},
};

static const index_def_t US_INDICES[] = {
    {"^GSPC", "S&P 500"},
    {"^IXIC", "Nasdaq Composite"},
    {"^SOX", "PHLX Semiconductor"},
    {"^VIX", "VIX"},
};

static void append_indices(sb_t *sb, sqlite3 *db, int64_t today) {
    char price_buf[40], date_buf[16];
    series_t s;

    sb_appendf(sb, "## Market indices\n\nTaiwan, at today's close:\n");
    for (size_t i = 0; i < sizeof(TW_INDICES) / sizeof(TW_INDICES[0]); i++) {
        load_index_series(db, TW_INDICES[i].code, today, false, &s);
        if (s.n == 0) {
            sb_appendf(sb, "  %s: not available\n", TW_INDICES[i].label);
            continue;
        }
        sb_appendf(sb, "  %s: %s", TW_INDICES[i].label, fmt_price(s.close[0], price_buf, sizeof(price_buf)));
        append_returns(sb, &s);
        if (s.date[0] != today) {
            fmt_date(s.date[0], date_buf, sizeof(date_buf));
            sb_appendf(sb, " | last close is from %s", date_buf);
        }
        sb_appendf(sb, "\n");
    }

    /* US rows are restricted to trade_date < today: see snapshot_builder.h. */
    bool header_done = false;
    for (size_t i = 0; i < sizeof(US_INDICES) / sizeof(US_INDICES[0]); i++) {
        load_index_series(db, US_INDICES[i].code, today, true, &s);
        if (s.n == 0) continue;
        if (!header_done) {
            fmt_date(s.date[0], date_buf, sizeof(date_buf));
            sb_appendf(sb, "\nUnited States, latest session that had closed before today's Taiwan session (%s):\n",
                       date_buf);
            header_done = true;
        }
        sb_appendf(sb, "  %s: %s", US_INDICES[i].label, fmt_price(s.close[0], price_buf, sizeof(price_buf)));
        append_returns(sb, &s);
        sb_appendf(sb, "\n");
    }
    if (!header_done) {
        sb_appendf(sb, "\nUnited States: no session had closed yet within the available history.\n");
    }
    sb_appendf(sb, "\n");
}

/* ---- stocks ------------------------------------------------------------------ */

typedef struct {
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    char name[NAME_MAXLEN];
    series_t series;
} stock_t;

/* Copies src into out, truncating at a UTF-8 character boundary: names are
 * Chinese (3 bytes per character) and a cut in the middle of a character
 * would put invalid UTF-8 into the prompt. */
static void copy_utf8(char *out, size_t out_size, const char *src) {
    if (out_size == 0) return;
    size_t n = strlen(src);
    if (n >= out_size) {
        n = out_size - 1;
        /* src[n] is the first byte left out; if it continues a character,
         * that character started inside the copy: drop it entirely. */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(out, src, n);
    out[n] = '\0';
}

static void lookup_name(sqlite3 *db, const char *ticker, const char *market, int64_t today, char *out,
                        size_t out_size) {
    out[0] = '\0';
    /* valid_to is exclusive. The fallback (ORDER BY ... DESC) still picks
     * the latest name that started on or before today, never a later one. */
    const char *sql =
        "SELECT name FROM securities WHERE ticker = ? AND market = ? AND valid_from <= ? "
        "ORDER BY (valid_to > ?) DESC, valid_from DESC LIMIT 1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return; /* table absent: no names */
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, today);
    sqlite3_bind_int64(stmt, 4, today);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        if (name) copy_utf8(out, out_size, name);
    }
    sqlite3_finalize(stmt);
}

/* ---- corporate actions in the market database ---------------------------------- */

/* One row of market.sqlite's corporate_actions table (see
 * python/etl/load_corporate_actions.py). A column that is NULL, or holds
 * something other than an INTEGER (which the loader never writes), is
 * treated as absent. */
typedef struct {
    char action_type[CA_ACTION_TYPE_MAXLEN];
    bool has_cash, has_stock, has_return, has_indicative, has_announced;
    int64_t cash_e12, stock_e12, return_e12, indicative_e12, announced_date;
    char target_ticker[TICKER_MAXLEN];
    char target_market[MARKET_MAXLEN];
} market_event_t;

#define MARKET_EVENT_COLUMNS                                                                            \
    "action_type, cash_dividend_e12, stock_dividend_ratio_e12, cash_return_per_share_e12, "            \
    "indicative_cash_dividend_e12, cash_amount_announced_date, COALESCE(target_ticker, ''), "          \
    "COALESCE(target_market, '')"

static bool column_i64(sqlite3_stmt *stmt, int col, int64_t *out) {
    *out = 0;
    if (sqlite3_column_type(stmt, col) != SQLITE_INTEGER) return false;
    *out = sqlite3_column_int64(stmt, col);
    return true;
}

static void read_market_event(sqlite3_stmt *stmt, market_event_t *ev) {
    memset(ev, 0, sizeof(*ev));
    const char *type = (const char *)sqlite3_column_text(stmt, 0);
    snprintf(ev->action_type, sizeof(ev->action_type), "%s", type ? type : "");
    ev->has_cash = column_i64(stmt, 1, &ev->cash_e12);
    ev->has_stock = column_i64(stmt, 2, &ev->stock_e12);
    ev->has_return = column_i64(stmt, 3, &ev->return_e12);
    ev->has_indicative = column_i64(stmt, 4, &ev->indicative_e12);
    ev->has_announced = column_i64(stmt, 5, &ev->announced_date);
    const char *tt = (const char *)sqlite3_column_text(stmt, 6);
    const char *tm = (const char *)sqlite3_column_text(stmt, 7);
    snprintf(ev->target_ticker, sizeof(ev->target_ticker), "%s", tt ? tt : "");
    snprintf(ev->target_market, sizeof(ev->target_market), "%s", tm ? tm : "");
}

static bool is_type(const char *action_type, const char *t) { return strcmp(action_type, t) == 0; }

static bool is_capital_change(const char *action_type) {
    return is_type(action_type, "capital_reduction") || is_type(action_type, "par_value_change");
}

typedef enum {
    CASH_ABSENT,     /* no cash amount known */
    CASH_KNOWN,      /* the (final) amount */
    CASH_INDICATIVE, /* final amount not yet public: the indicative one */
    CASH_NOT_FINAL   /* final amount not yet public and no indicative amount */
} cash_state_t;

/* The cash per share of an event as it was known on `today`. For the few
 * dividends whose final amount was announced after the ex-date
 * (indicative amount or announcement date present), the indicative
 * amount is used until today is after the announcement date, the same
 * rule as the bank's agent view; with no announcement date it stays
 * indicative. */
static cash_state_t event_cash_as_of(const market_event_t *ev, int64_t today, int64_t *out_e12) {
    *out_e12 = 0;
    if (is_capital_change(ev->action_type)) {
        if (!ev->has_return) return CASH_ABSENT;
        *out_e12 = ev->return_e12;
        return CASH_KNOWN;
    }
    if (!is_type(ev->action_type, "cash_dividend") && !is_type(ev->action_type, "cash_and_stock_dividend")) {
        return CASH_ABSENT;
    }
    bool late = ev->has_indicative || ev->has_announced;
    bool final_public = ev->has_announced && today > ev->announced_date;
    if (late && !final_public) {
        if (!ev->has_indicative) return CASH_NOT_FINAL;
        *out_e12 = ev->indicative_e12;
        return CASH_INDICATIVE;
    }
    if (!ev->has_cash) return CASH_ABSENT;
    *out_e12 = ev->cash_e12;
    return CASH_KNOWN;
}

/* Per-share cash of one of the agent's own events, looked up by event id,
 * only when its ex-date is on or before today. CASH_ABSENT when the table
 * (an older market database) or the row is missing. */
static cash_state_t own_event_cash_per_share(sqlite3 *db, const char *event_id, int64_t today, int64_t *out_e12) {
    *out_e12 = 0;
    if (event_id[0] == '\0') return CASH_ABSENT;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT " MARKET_EVENT_COLUMNS " FROM corporate_actions WHERE event_id = ? "
                           "AND ex_date <= ?;",
                           -1, &stmt, NULL) != SQLITE_OK) {
        return CASH_ABSENT;
    }
    sqlite3_bind_text(stmt, 1, event_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, today);
    cash_state_t state = CASH_ABSENT;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        market_event_t ev;
        read_market_event(stmt, &ev);
        state = event_cash_as_of(&ev, today, out_e12);
    }
    sqlite3_finalize(stmt);
    return state;
}

/* Notes for the stock table: one " | ..." per event of this stock whose
 * ex-date is exactly today, explaining today's price gap. Nothing else of
 * the table is read; an older database without it gives no notes. */
static void append_ex_date_notes(sb_t *sb, sqlite3 *db, const char *ticker, const char *market, int64_t today) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT " MARKET_EVENT_COLUMNS " FROM corporate_actions WHERE ticker = ? AND market = ? "
                           "AND ex_date = ? ORDER BY event_id;",
                           -1, &stmt, NULL) != SQLITE_OK) {
        return;
    }
    sqlite3_bind_text(stmt, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, today);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        market_event_t ev;
        read_market_event(stmt, &ev);
        const char *type = ev.action_type;
        if (is_capital_change(type)) {
            sb_appendf(sb, " | capital change effective today");
            continue;
        }
        if (is_type(type, "share_conversion")) {
            if (ev.target_ticker[0] != '\0') {
                sb_appendf(sb, " | share conversion into %s effective today", ev.target_ticker);
            } else {
                sb_appendf(sb, " | share conversion effective today");
            }
            continue;
        }
        bool cash_type = is_type(type, "cash_dividend") || is_type(type, "cash_and_stock_dividend");
        bool stock_type = is_type(type, "stock_dividend") || is_type(type, "cash_and_stock_dividend");
        if (!cash_type && !stock_type) {
            sb_appendf(sb, " | corporate action effective today");
            continue;
        }
        int64_t per_share = 0;
        cash_state_t cash = event_cash_as_of(&ev, today, &per_share);
        /* An amount or ratio given as exactly zero is no event for the price. */
        bool cash_part = cash_type && !(cash == CASH_KNOWN && per_share == 0);
        bool stock_part = stock_type && !(ev.has_stock && ev.stock_e12 == 0);
        char amount[96] = "", ps[48];
        if (cash_part && cash == CASH_KNOWN) {
            snprintf(amount, sizeof(amount), ", %s per share", fmt_per_share(per_share, ps, sizeof(ps)));
        } else if (cash_part && cash == CASH_INDICATIVE) {
            snprintf(amount, sizeof(amount), ", %s per share (indicative, final amount not yet announced)",
                     fmt_per_share(per_share, ps, sizeof(ps)));
        } else if (cash_part && cash == CASH_NOT_FINAL) {
            snprintf(amount, sizeof(amount), ", amount not yet final");
        }
        if (cash_part && stock_part) {
            if (cash == CASH_KNOWN || cash == CASH_INDICATIVE) {
                sb_appendf(sb, " | ex-dividend and ex-rights today%s plus a stock dividend", amount);
            } else {
                sb_appendf(sb, " | ex-dividend and ex-rights today (cash and stock dividend)%s", amount);
            }
        } else if (cash_part) {
            sb_appendf(sb, " | ex-dividend today%s", amount);
        } else if (stock_part) {
            sb_appendf(sb, " | ex-rights today (stock dividend)");
        }
    }
    sqlite3_finalize(stmt);
}

static void fill_stock(sqlite3 *db, stock_t *st, const char *ticker, const char *market, int64_t today) {
    memset(st, 0, sizeof(*st));
    snprintf(st->ticker, sizeof(st->ticker), "%s", ticker);
    snprintf(st->market, sizeof(st->market), "%s", market);
    lookup_name(db, ticker, market, today, st->name, sizeof(st->name));
    load_stock_series(db, ticker, market, today, &st->series);
}

/* The most actively traded stocks: ranked by average daily turnover
 * (price x shares) over the trailing window [window_start, today], and
 * restricted to stocks that traded and were tradable today. Uses only
 * bars dated <= today, so the list an agent sees on day T can be
 * reproduced from data available on day T.
 * A window day without a trade counts as zero turnover, so the ranking is
 * by SUM, not AVG: AVG over traded days only would rank a stock that
 * traded once in the window (a new listing, or one back from a halt) by
 * that single day. Every stock shares the same window, so ranking by the
 * sum is ranking by the average over the window's trading days. */
static int select_universe(sqlite3 *db, int64_t window_start, int64_t today, int limit, stock_t *out) {
    const char *sql =
        "SELECT ticker, market FROM market_daily_bars "
        "WHERE trade_date >= ? AND trade_date <= ? AND close IS NOT NULL AND volume > 0 "
        "GROUP BY ticker, market "
        "HAVING SUM(CASE WHEN trade_date = ? AND is_suspended = 0 AND is_delisted = 0 THEN 1 ELSE 0 END) = 1 "
        "ORDER BY SUM(1.0 * COALESCE(vwap, close) * volume) DESC, ticker ASC, market ASC LIMIT ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_int64(stmt, 1, window_start);
    sqlite3_bind_int64(stmt, 2, today);
    sqlite3_bind_int64(stmt, 3, today);
    sqlite3_bind_int(stmt, 4, limit);

    char tickers[SNAPSHOT_MAX_UNIVERSE_SIZE][TICKER_MAXLEN];
    char markets[SNAPSHOT_MAX_UNIVERSE_SIZE][MARKET_MAXLEN];
    int n = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW && n < limit) {
        snprintf(tickers[n], TICKER_MAXLEN, "%s", (const char *)sqlite3_column_text(stmt, 0));
        snprintf(markets[n], MARKET_MAXLEN, "%s", (const char *)sqlite3_column_text(stmt, 1));
        n++;
    }
    sqlite3_finalize(stmt);

    for (int i = 0; i < n; i++) fill_stock(db, &out[i], tickers[i], markets[i], today);
    return n;
}

static void append_stock_line(sb_t *sb, sqlite3 *db, const stock_t *st, int64_t today) {
    const series_t *s = &st->series;
    if (s->n == 0) {
        sb_appendf(sb, "%s | %s | %s | no price history yet", st->ticker, st->market, st->name);
        append_ex_date_notes(sb, db, st->ticker, st->market, today);
        sb_appendf(sb, "\n");
        return;
    }
    char close_buf[40], hi_buf[40], lo_buf[40], pct[4][24], vol_buf[24];
    static const int LOOKBACKS[] = {1, 5, 20, 60};
    for (int i = 0; i < 4; i++) {
        double r = 0.0;
        bool has = series_return(s, LOOKBACKS[i], &r);
        fmt_pct(has, r, pct[i], sizeof(pct[i]));
    }

    int window = s->n < 20 ? s->n : 20;
    int64_t hi = s->high[0], lo = s->low[0];
    for (int i = 1; i < window; i++) {
        if (s->high[i] > hi) hi = s->high[i];
        if (s->low[i] < lo) lo = s->low[i];
    }

    /* Today's volume relative to the average of up to 20 earlier days.
     * Needs at least 5 earlier days to mean anything. */
    int prior = s->n - 1 < 20 ? s->n - 1 : 20;
    snprintf(vol_buf, sizeof(vol_buf), "n/a");
    if (prior >= 5) {
        double sum = 0.0;
        for (int i = 1; i <= prior; i++) sum += (double)s->volume[i];
        if (sum > 0.0) snprintf(vol_buf, sizeof(vol_buf), "%.2fx", (double)s->volume[0] / (sum / prior));
    }

    /* One field per column of the header in snapshot_build_text(). */
    sb_appendf(sb, "%s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s", st->ticker, st->market, st->name,
               fmt_price(s->close[0], close_buf, sizeof(close_buf)), pct[0], pct[1], pct[2], pct[3],
               fmt_price(hi, hi_buf, sizeof(hi_buf)), fmt_price(lo, lo_buf, sizeof(lo_buf)), vol_buf);
    if (s->date[0] != today) {
        char date_buf[16];
        fmt_date(s->date[0], date_buf, sizeof(date_buf));
        sb_appendf(sb, " | did not trade today, last close is from %s", date_buf);
    }
    append_ex_date_notes(sb, db, st->ticker, st->market, today);
    sb_appendf(sb, "\n");
}

/* ---- account ----------------------------------------------------------------- */

typedef struct {
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    int64_t shares;
    int64_t average_cost_scaled;
} position_row_t;

/* A JSON number that fits in int64_t. Casting a double outside that range
 * (or NaN) to int64_t is undefined behaviour, so such values are rejected. */
static bool json_get_i64(const cJSON *obj, const char *key, int64_t *out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item)) return false;
    double v = item->valuedouble;
    if (!(v >= -9223372036854775808.0 && v < 9223372036854775808.0)) return false;
    *out = (int64_t)v;
    return true;
}

static int64_t json_i64(const cJSON *obj, const char *key) {
    int64_t v = 0;
    return json_get_i64(obj, key, &v) ? v : 0;
}

static const char *json_str(const cJSON *obj, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(item) && item->valuestring) ? item->valuestring : "";
}

/* GET /account/me. False when the body is missing or has no usable cash
 * balance. A missing available_cash_scaled means "same as cash"; a
 * missing (older bank) or negative cash_receivable_scaled means 0. */
static bool parse_account(const char *account_json, int64_t *cash, int64_t *available, int64_t *realized,
                          int64_t *receivable) {
    *cash = *available = *realized = *receivable = 0;
    cJSON *acct = account_json ? cJSON_Parse(account_json) : NULL;
    bool ok = cJSON_IsObject(acct) && json_get_i64(acct, "cash_balance_scaled", cash);
    if (ok) {
        if (!json_get_i64(acct, "available_cash_scaled", available)) *available = *cash;
        *realized = json_i64(acct, "realized_pnl_scaled");
        int64_t r = json_i64(acct, "cash_receivable_scaled");
        *receivable = r > 0 ? r : 0;
    }
    cJSON_Delete(acct);
    return ok;
}

/* GET /portfolio/me. Returns the number of positions, or -1 when the body
 * is missing or not a JSON array: "no holdings" and "holdings unknown"
 * must not look the same. */
static int parse_positions(const char *portfolio_json, position_row_t *out, int max_out) {
    if (portfolio_json == NULL) return -1;
    cJSON *arr = cJSON_Parse(portfolio_json);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return -1;
    }
    int n = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        if (n >= max_out) break;
        int64_t shares = json_i64(item, "shares");
        const char *ticker = json_str(item, "ticker");
        const char *market = json_str(item, "market");
        if (shares <= 0 || ticker[0] == '\0' || market[0] == '\0') continue;
        snprintf(out[n].ticker, sizeof(out[n].ticker), "%s", ticker);
        snprintf(out[n].market, sizeof(out[n].market), "%s", market);
        out[n].shares = shares;
        out[n].average_cost_scaled = json_i64(item, "average_cost_scaled");
        n++;
    }
    cJSON_Delete(arr);
    return n;
}

/* Values positions at the latest close on or before as_of; a stock with no
 * bar at all up to that date is valued at its average cost (flat P&L).
 * ref_close / ref_date (may be NULL) receive the price used and its bar
 * date (0 = no bar). A position whose own market value, cost or P&L does
 * not fit in int64 is left out of both totals; the totals themselves are
 * clamped instead of overflowing. Shared by the snapshot text and
 * snapshot_value_account() so both always agree. */
static void value_positions(sqlite3 *db, const position_row_t *p, int n, int64_t as_of, int64_t *ref_close,
                            int64_t *ref_date, int64_t *out_value, int64_t *out_unrealized) {
    int64_t value = 0, unrealized = 0;
    series_t s;
    for (int i = 0; i < n; i++) {
        load_stock_series(db, p[i].ticker, p[i].market, as_of, &s);
        int64_t ref = s.n > 0 ? s.close[0] : p[i].average_cost_scaled;
        if (ref_close) ref_close[i] = ref;
        if (ref_date) ref_date[i] = s.n > 0 ? s.date[0] : 0;
        int64_t mv = 0, cost = 0, pnl = 0;
        if (!money_mul_shares_price(p[i].shares, ref, &mv) ||
            !money_mul_shares_price(p[i].shares, p[i].average_cost_scaled, &cost) || !money_sub(mv, cost, &pnl)) {
            continue;
        }
        value = sat_add(value, mv);
        unrealized = sat_add(unrealized, pnl);
    }
    *out_value = value;
    *out_unrealized = unrealized;
}

int snapshot_value_account(sqlite3 *market_db, int64_t as_of_date, const char *account_json,
                           const char *portfolio_json, int64_t *out_cash_scaled,
                           int64_t *out_holdings_value_scaled, int64_t *out_unrealized_scaled,
                           int64_t *out_realized_scaled, int64_t *out_receivable_scaled) {
    if (market_db == NULL) return -1;
    int64_t cash = 0, available = 0, realized = 0, receivable = 0;
    if (!parse_account(account_json, &cash, &available, &realized, &receivable)) return -1;

    position_row_t *positions = (position_row_t *)calloc(MAX_POSITIONS, sizeof(position_row_t));
    if (positions == NULL) return -1;
    int n = parse_positions(portfolio_json, positions, MAX_POSITIONS);
    if (n < 0) {
        free(positions);
        return -1;
    }
    int64_t value = 0, unrealized = 0;
    value_positions(market_db, positions, n, as_of_date, NULL, NULL, &value, &unrealized);
    free(positions);

    if (out_cash_scaled) *out_cash_scaled = cash;
    if (out_holdings_value_scaled) *out_holdings_value_scaled = value;
    if (out_unrealized_scaled) *out_unrealized_scaled = unrealized;
    if (out_realized_scaled) *out_realized_scaled = realized;
    if (out_receivable_scaled) *out_receivable_scaled = receivable;
    return 0;
}

/* ---- the agent's own corporate-action ledger ---------------------------------------- */

/* One row of GET /corporate-actions/me that passed the point-in-time
 * checks of parse_ledger(). */
typedef struct {
    char event_id[CA_EVENT_ID_MAXLEN];
    char ticker[TICKER_MAXLEN];
    char market[MARKET_MAXLEN];
    char action_type[CA_ACTION_TYPE_MAXLEN];
    char new_ticker[TICKER_MAXLEN];
    int64_t ex_date;
    int64_t payment_date; /* 0 = none announced */
    int64_t shares_held, shares_after, new_shares;
    int64_t avg_before, avg_after;
    int64_t entitlement;  /* cash owed by the event, whole TWD x MONEY_SCALE */
    int64_t receivable;   /* still owed as of today (0 when unhandled or paid) */
    int64_t received;     /* paid into cash on or before today */
    bool indicative;      /* entitlement is the indicative amount */
    bool paid_by_today;   /* marked paid AND payment_date <= today */
    bool applied;         /* status APPLIED or PARTIAL_MISSING_FIELD */
    bool partial;         /* status PARTIAL_MISSING_FIELD */
} ledger_row_t;

static int64_t non_negative(int64_t v) { return v > 0 ? v : 0; }

/* Parses GET /corporate-actions/me. Returns the number of rows kept
 * (*out is heap-allocated, caller frees; NULL when 0), or -1 when the
 * body is missing or not a JSON array (ledger unknown).
 * Point-in-time, independent of the bank's own filter: a row with an
 * ex-date after today is dropped, and a payment counts as received only
 * when the row is marked paid and its payment date is on or before
 * today. A row marked paid with a later payment date (a bank state from
 * after today) is neither owed nor received in the text. */
static int parse_ledger(const char *json, int64_t today, ledger_row_t **out) {
    *out = NULL;
    if (json == NULL) return -1;
    cJSON *arr = cJSON_Parse(json);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return -1;
    }
    int cap = cJSON_GetArraySize(arr);
    ledger_row_t *rows = cap > 0 ? (ledger_row_t *)calloc((size_t)cap, sizeof(ledger_row_t)) : NULL;
    if (cap > 0 && rows == NULL) {
        cJSON_Delete(arr);
        return -1;
    }
    int n = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        if (rows == NULL || n >= cap || !cJSON_IsObject(item)) continue;
        int64_t ex_date = json_i64(item, "ex_date");
        const char *ticker = json_str(item, "ticker");
        const char *market = json_str(item, "market");
        if (ex_date <= 0 || ex_date > today || ticker[0] == '\0' || market[0] == '\0') continue;
        ledger_row_t *r = &rows[n++];
        snprintf(r->event_id, sizeof(r->event_id), "%s", json_str(item, "event_id"));
        snprintf(r->ticker, sizeof(r->ticker), "%s", ticker);
        snprintf(r->market, sizeof(r->market), "%s", market);
        snprintf(r->action_type, sizeof(r->action_type), "%s", json_str(item, "action_type"));
        snprintf(r->new_ticker, sizeof(r->new_ticker), "%s", json_str(item, "new_ticker"));
        r->ex_date = ex_date;
        r->payment_date = non_negative(json_i64(item, "payment_date")); /* null -> 0 */
        r->shares_held = json_i64(item, "shares_held");
        r->shares_after = json_i64(item, "shares_after");
        r->new_shares = json_i64(item, "new_shares");
        r->avg_before = json_i64(item, "average_cost_before_scaled");
        r->avg_after = json_i64(item, "average_cost_after_scaled");
        r->entitlement = non_negative(json_i64(item, "cash_entitlement_scaled"));
        r->indicative = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "amount_is_indicative"));
        const char *status = json_str(item, "status");
        r->partial = strcmp(status, CA_STATUS_PARTIAL_MISSING_FIELD) == 0;
        r->applied = r->partial || strcmp(status, CA_STATUS_APPLIED) == 0;
        bool marked_paid = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "paid"));
        r->paid_by_today = marked_paid && r->payment_date > 0 && r->payment_date <= today;
        int64_t credited = non_negative(json_i64(item, "cash_credited_scaled"));
        r->received = (r->applied && r->paid_by_today) ? credited : 0;
        if (r->applied && !marked_paid) {
            int64_t open = 0;
            if (!json_get_i64(item, "cash_receivable_scaled", &open) && !money_sub(r->entitlement, credited, &open)) {
                open = 0;
            }
            r->receivable = non_negative(open);
        }
    }
    cJSON_Delete(arr);
    if (n == 0) {
        free(rows);
        rows = NULL;
    }
    *out = rows;
    return n;
}

/* "dividend" or "capital return": what the cash of an event is. */
static const char *cash_kind(const char *action_type) {
    return is_capital_change(action_type) ? "capital return" : "dividend";
}

/* When an amount owed is paid, from today's point of view. */
static void append_payment_when(sb_t *sb, const ledger_row_t *r, int64_t today, bool after_comma) {
    char date_buf[16];
    const char *sep = after_comma ? ", " : " ";
    if (r->paid_by_today) {
        fmt_date(r->payment_date, date_buf, sizeof(date_buf));
        sb_appendf(sb, "%spaid on %s", sep, date_buf);
    } else if (r->payment_date == 0) {
        sb_appendf(sb, ", payment date not announced");
    } else if (r->payment_date > today) {
        fmt_date(r->payment_date, date_buf, sizeof(date_buf));
        sb_appendf(sb, "%sto be paid on %s", sep, date_buf);
    } else {
        fmt_date(r->payment_date, date_buf, sizeof(date_buf));
        sb_appendf(sb, "%sdue on %s, not yet paid", sep, date_buf);
    }
}

static int calendar_index_of(const snapshot_inputs_t *in, int64_t date) {
    for (int i = 0; i < in->calendar_len; i++) {
        if (in->calendar[i] == date) return i;
    }
    return -1;
}

/* Date the current position was opened: walk the trade history in order
 * and remember the fill date each time holdings go from zero to positive.
 * Trades settled after today are ignored (point-in-time rule).
 * Returns 0 when it cannot be determined. */
static int64_t position_open_date(const cJSON *trades, const char *ticker, const char *market, int64_t today) {
    if (!cJSON_IsArray(trades)) return 0;
    int64_t running = 0, open_date = 0;
    /* GET /trades/me is not guaranteed to be sorted: process in date order. */
    int64_t last_done_date = 0;
    for (;;) {
        int64_t next_date = 0;
        const cJSON *t;
        cJSON_ArrayForEach(t, trades) {
            if (strcmp(json_str(t, "ticker"), ticker) != 0 || strcmp(json_str(t, "market"), market) != 0) continue;
            int64_t d = json_i64(t, "settlement_date");
            if (d > last_done_date && d <= today && (next_date == 0 || d < next_date)) next_date = d;
        }
        if (next_date == 0) break;
        cJSON_ArrayForEach(t, trades) {
            if (strcmp(json_str(t, "ticker"), ticker) != 0 || strcmp(json_str(t, "market"), market) != 0) continue;
            if (json_i64(t, "settlement_date") != next_date) continue;
            int64_t shares = json_i64(t, "shares");
            if (shares <= 0) continue;
            if (strcmp(json_str(t, "side"), "BUY") == 0) {
                if (running <= 0) open_date = next_date;
                running = sat_add(running, shares);
            } else {
                running = sat_add(running, -shares);
                if (running <= 0) {
                    running = 0;
                    open_date = 0;
                }
            }
        }
        last_done_date = next_date;
    }
    return open_date;
}

/* num_positions < 0 means the portfolio could not be read; num_ledger < 0
 * means the corporate-action ledger is unknown (then the amount owed is
 * the account's cash_receivable_scaled, and nothing is said per holding). */
static void append_account(sb_t *sb, const snapshot_inputs_t *in, int64_t today, const position_row_t *positions,
                           int num_positions, const cJSON *trades, const ledger_row_t *ledger, int num_ledger) {
    char a[48], b[48], c[48], d[48];
    int64_t cash = 0, realized = 0, available = 0, account_receivable = 0;
    bool have_account = parse_account(in->account_json, &cash, &available, &realized, &account_receivable);

    sb_appendf(sb, "## Your account\n\n");
    if (!have_account || num_positions < 0) {
        sb_appendf(sb, "Account data is unavailable today.\n\n");
        return;
    }

    /* Owed: from the ledger rows that passed the point-in-time checks when
     * the ledger is available (the same amounts the bank sums into
     * cash_receivable_scaled), otherwise the account's own figure. */
    int64_t owed = 0, received = 0;
    if (num_ledger >= 0) {
        for (int i = 0; i < num_ledger; i++) {
            owed = sat_add(owed, ledger[i].receivable);
            received = sat_add(received, ledger[i].received);
        }
    } else {
        owed = account_receivable;
    }

    int64_t holdings_value = 0, unrealized = 0;
    int64_t ref[MAX_POSITIONS], ref_date[MAX_POSITIONS];
    value_positions(in->market_db, positions, num_positions, today, ref, ref_date, &holdings_value, &unrealized);
    /* Cash owed after an ex-date is part of the account's value: without
     * it an ex-dividend day would look like a loss of the dividend. */
    int64_t total = sat_add(sat_add(cash, holdings_value), owed);
    const char *total_label =
        owed != 0 ? "Total account value (cash, stock holdings and the amount owed to you)" : "Total account value";

    sb_appendf(sb, "Cash: %s\n", fmt_money(cash, a, sizeof(a)));
    if (available != cash) {
        sb_appendf(sb, "Cash available for new orders: %s\n", fmt_money(available, a, sizeof(a)));
    }
    sb_appendf(sb, "Stock holdings at today's close: %s\n", fmt_money(holdings_value, a, sizeof(a)));
    if (owed != 0) {
        sb_appendf(sb, "Dividends and capital returns owed to you, not yet paid: %s\n", fmt_money(owed, a, sizeof(a)));
    }
    if (in->initial_cash_scaled > 0) {
        double ret = ((double)total - (double)in->initial_cash_scaled) / (double)in->initial_cash_scaled;
        sb_appendf(sb, "%s: %s (%s since the start; starting capital %s)\n", total_label,
                   fmt_money(total, a, sizeof(a)), fmt_pct(true, ret, b, sizeof(b)),
                   fmt_money(in->initial_cash_scaled, c, sizeof(c)));
    } else {
        sb_appendf(sb, "%s: %s\n", total_label, fmt_money(total, a, sizeof(a)));
    }
    sb_appendf(sb, "Realized P&L so far: %s | Unrealized P&L on current holdings: %s\n",
               fmt_money_signed(realized, a, sizeof(a)), fmt_money_signed(unrealized, b, sizeof(b)));
    if (received != 0) {
        sb_appendf(sb, "Dividends and capital returns received in cash so far: %s\n",
                   fmt_money(received, a, sizeof(a)));
    }
    sb_appendf(sb, "\n");

    if (num_positions == 0) {
        sb_appendf(sb, "Holdings: none. The whole account is in cash.\n\n");
        return;
    }

    sb_appendf(sb, "Holdings:\n");
    for (int i = 0; i < num_positions; i++) {
        const position_row_t *p = &positions[i];
        char name[NAME_MAXLEN], shares_buf[32], date_buf[16];
        lookup_name(in->market_db, p->ticker, p->market, today, name, sizeof(name));
        fmt_commas((long long)p->shares, shares_buf, sizeof(shares_buf));

        sb_appendf(sb, "  %s %s %s: %s shares | average cost %s | ", p->ticker, p->market, name, shares_buf,
                   fmt_price(p->average_cost_scaled, a, sizeof(a)));
        if (ref_date[i] == today) {
            sb_appendf(sb, "today's close %s", fmt_price(ref[i], b, sizeof(b)));
        } else if (ref_date[i] > 0) {
            fmt_date(ref_date[i], date_buf, sizeof(date_buf));
            sb_appendf(sb, "last close %s (from %s, did not trade today)", fmt_price(ref[i], b, sizeof(b)),
                       date_buf);
        } else {
            sb_appendf(sb, "no closing price yet, valued at average cost");
        }

        int64_t mv = 0, cost = 0, pnl = 0;
        if (money_mul_shares_price(p->shares, ref[i], &mv) &&
            money_mul_shares_price(p->shares, p->average_cost_scaled, &cost) && money_sub(mv, cost, &pnl)) {
            bool has_pct = p->average_cost_scaled > 0;
            double pct = has_pct ? (double)ref[i] / (double)p->average_cost_scaled - 1.0 : 0.0;
            sb_appendf(sb, " | unrealized %s (%s)", fmt_money_signed(pnl, c, sizeof(c)),
                       fmt_pct(has_pct, pct, d, sizeof(d)));
        } else {
            sb_appendf(sb, " | unrealized n/a");
        }

        int64_t opened = position_open_date(trades, p->ticker, p->market, today);
        int open_idx = opened > 0 ? calendar_index_of(in, opened) : -1;
        if (open_idx >= 0 && open_idx <= in->day_index) {
            fmt_date(opened, date_buf, sizeof(date_buf));
            int days = in->day_index - open_idx;
            sb_appendf(sb, " | held since %s (%d trading day%s)", date_buf, days, days == 1 ? "" : "s");
        }

        /* Cash this position is owed and has not received yet. */
        for (int k = 0; k < num_ledger; k++) {
            const ledger_row_t *r = &ledger[k];
            if (r->receivable <= 0 || strcmp(r->ticker, p->ticker) != 0 || strcmp(r->market, p->market) != 0) continue;
            sb_appendf(sb, " | %s %s%s", cash_kind(r->action_type), fmt_money(r->receivable, a, sizeof(a)),
                       r->indicative ? " (indicative, final amount not yet announced)" : "");
            append_payment_when(sb, r, today, false);
        }
        sb_appendf(sb, "\n");
    }
    sb_appendf(sb, "\n");
}

/* ---- corporate actions on the agent's own holdings ---------------------------------- */

/* "a cash dividend", "a capital reduction", ... */
static const char *event_noun(const char *action_type) {
    if (is_type(action_type, "cash_dividend")) return "a cash dividend";
    if (is_type(action_type, "stock_dividend")) return "a stock dividend";
    if (is_type(action_type, "cash_and_stock_dividend")) return "a cash and stock dividend";
    if (is_type(action_type, "capital_reduction")) return "a capital reduction";
    if (is_type(action_type, "par_value_change")) return "a par-value change";
    if (is_type(action_type, "share_conversion")) return "a share conversion";
    return "a corporate action";
}

/* The line for an event's ex-date (without the leading date). */
static void append_ex_event(sb_t *sb, sqlite3 *db, const ledger_row_t *r, int64_t today) {
    char a[48], b[48], c[48];
    const char *type = r->action_type;
    if (!r->applied) {
        sb_appendf(sb, "%s had %s, but your account was not adjusted for it: your shares, average cost and cash "
                       "are unchanged.",
                   r->ticker, event_noun(type));
        return;
    }

    if (is_type(type, "cash_dividend")) {
        sb_appendf(sb, "%s went ex-dividend", r->ticker);
    } else if (is_type(type, "stock_dividend")) {
        sb_appendf(sb, "%s went ex-rights (stock dividend)", r->ticker);
    } else if (is_type(type, "cash_and_stock_dividend")) {
        sb_appendf(sb, "%s went ex-dividend and ex-rights", r->ticker);
    } else if (is_type(type, "capital_reduction")) {
        sb_appendf(sb, "%s reduced its capital", r->ticker);
    } else if (is_type(type, "par_value_change")) {
        sb_appendf(sb, "%s changed its par value", r->ticker);
    } else if (is_type(type, "share_conversion")) {
        sb_appendf(sb, "%s was converted into %s", r->ticker, r->new_ticker[0] ? r->new_ticker : "another stock");
    } else {
        sb_appendf(sb, "%s had a corporate action", r->ticker);
    }

    char held[32];
    fmt_commas((long long)r->shares_held, held, sizeof(held));
    const char *sep = ": ";
    if (r->entitlement > 0) {
        int64_t per_share = 0;
        cash_state_t cs = own_event_cash_per_share(db, r->event_id, today, &per_share);
        bool show_per_share = (cs == CASH_KNOWN || cs == CASH_INDICATIVE) && per_share > 0;
        if (show_per_share) {
            sb_appendf(sb, "%s%s per share%s on your %s shares, %s", sep, fmt_per_share(per_share, a, sizeof(a)),
                       is_capital_change(type) ? " returned" : "", held, fmt_money(r->entitlement, b, sizeof(b)));
        } else {
            sb_appendf(sb, "%s%s %s on your %s shares", sep, fmt_money(r->entitlement, b, sizeof(b)),
                       cash_kind(type), held);
        }
        if (r->indicative) sb_appendf(sb, " (indicative, final amount not yet announced)");
        append_payment_when(sb, r, today, true);
        sep = "; ";
    }

    if (is_type(type, "share_conversion")) {
        char got[32];
        fmt_commas((long long)r->new_shares, got, sizeof(got));
        sb_appendf(sb, "%syour %s shares of %s became %s shares of %s, at an average cost of %s", sep, held, r->ticker,
                   got, r->new_ticker[0] ? r->new_ticker : "the new stock", fmt_price(r->avg_after, a, sizeof(a)));
    } else if (r->shares_after != r->shares_held) {
        char after[32];
        fmt_commas((long long)r->shares_after, after, sizeof(after));
        sb_appendf(sb, "%syour %s shares became %s and your average cost went from %s to %s", sep, held, after,
                   fmt_price(r->avg_before, b, sizeof(b)), fmt_price(r->avg_after, c, sizeof(c)));
    } else if (r->avg_after != r->avg_before) {
        sb_appendf(sb, "%syour average cost went from %s to %s", sep, fmt_price(r->avg_before, b, sizeof(b)),
                   fmt_price(r->avg_after, c, sizeof(c)));
    } else if (r->entitlement <= 0) {
        sb_appendf(sb, "%syour shares and average cost did not change", sep);
    }
    sb_appendf(sb, ".");
    if (r->partial) sb_appendf(sb, " Part of this event could not be applied to your account.");
}

typedef struct {
    int64_t date;
    int row;
    bool payment; /* false: the ex-date line, true: the payment line */
} event_line_t;

/* Corporate actions on the agent's own holdings within the window of
 * "Your recent decisions" (the last recent_days trading days, not before
 * the first backtest day) and today, one line each, by date. Nothing at
 * all, not even the heading, when there is no such event. */
static void append_corporate_actions(sb_t *sb, const snapshot_inputs_t *in, int64_t today, const ledger_row_t *ledger,
                                     int num_ledger) {
    if (num_ledger <= 0) return;
    int recent = in->recent_days > 0 ? in->recent_days : SNAPSHOT_DEFAULT_RECENT_DAYS;
    int first = in->day_index - recent;
    if (first < in->first_backtest_index) first = in->first_backtest_index;
    int64_t window_start = in->calendar[first];

    event_line_t *lines = (event_line_t *)calloc((size_t)num_ledger * 2, sizeof(event_line_t));
    if (lines == NULL) {
        sb->failed = 1;
        return;
    }
    int n = 0;
    for (int i = 0; i < num_ledger; i++) {
        const ledger_row_t *r = &ledger[i];
        if (r->ex_date >= window_start && r->ex_date <= today) lines[n++] = (event_line_t){r->ex_date, i, false};
        if (r->paid_by_today && r->received > 0 && r->payment_date >= window_start) {
            lines[n++] = (event_line_t){r->payment_date, i, true};
        }
    }
    /* Stable insertion sort by date: same-date lines keep the ledger's order. */
    for (int i = 1; i < n; i++) {
        event_line_t key = lines[i];
        int j = i - 1;
        while (j >= 0 && lines[j].date > key.date) {
            lines[j + 1] = lines[j];
            j--;
        }
        lines[j + 1] = key;
    }

    if (n > 0) {
        sb_appendf(sb, "## Dividends and other corporate actions on your holdings\n\n");
        for (int i = 0; i < n; i++) {
            const ledger_row_t *r = &ledger[lines[i].row];
            char date_buf[16], a[48];
            fmt_date(lines[i].date, date_buf, sizeof(date_buf));
            sb_appendf(sb, "%s: ", date_buf);
            if (lines[i].payment) {
                sb_appendf(sb, "%s %s from %s was paid into your cash.", fmt_money(r->received, a, sizeof(a)),
                           cash_kind(r->action_type), r->ticker);
            } else {
                append_ex_event(sb, in->market_db, r, today);
            }
            sb_appendf(sb, "\n");
        }
        sb_appendf(sb, "\n");
    }
    free(lines);
}

/* ---- recent activity ---------------------------------------------------------- */

static const cJSON *find_order(const cJSON *orders, const char *client_order_id) {
    if (!cJSON_IsArray(orders)) return NULL;
    const cJSON *o;
    cJSON_ArrayForEach(o, orders) {
        if (strcmp(json_str(o, "client_order_id"), client_order_id) == 0) return o;
    }
    return NULL;
}

static const cJSON *find_trade(const cJSON *trades, int64_t order_id) {
    if (!cJSON_IsArray(trades) || order_id <= 0) return NULL;
    const cJSON *t;
    cJSON_ArrayForEach(t, trades) {
        if (json_i64(t, "order_id") == order_id) return t;
    }
    return NULL;
}

/* orders is the parsed GET /orders/me body (NULL or not an array when it
 * could not be loaded); client_order_id is the order the agent decided. */
static void append_order_outcome(sb_t *sb, const cJSON *orders, const char *client_order_id, const cJSON *trades,
                                 bool is_sell) {
    char a[48], b[48], date_buf[16];
    if (!cJSON_IsArray(orders)) {
        /* Without the order list nothing is known: do not claim a rejection. */
        sb_appendf(sb, "outcome unknown (your order list could not be loaded today)");
        return;
    }
    const cJSON *order = find_order(orders, client_order_id);
    if (order == NULL) {
        sb_appendf(sb, "not accepted by the broker (for example: not tradable that day, or a buy and sell "
                       "of the same stock on the same day)");
        return;
    }
    const char *status = json_str(order, "status");
    if (strcmp(status, "FILLED") == 0) {
        const cJSON *t = find_trade(trades, json_i64(order, "order_id"));
        if (t == NULL) {
            sb_appendf(sb, "filled");
            return;
        }
        fmt_date(json_i64(t, "settlement_date"), date_buf, sizeof(date_buf));
        int64_t fees = sat_add(json_i64(t, "commission_scaled"), json_i64(t, "tax_scaled"));
        sb_appendf(sb, "filled on %s at %s (fees and tax %s)", date_buf,
                   fmt_price(json_i64(t, "execution_price_scaled"), a, sizeof(a)), fmt_money(fees, b, sizeof(b)));
        if (is_sell) {
            sb_appendf(sb, ", realized P&L %s",
                       fmt_money_signed(json_i64(t, "realized_pnl_delta_scaled"), a, sizeof(a)));
        }
    } else if (strcmp(status, "REJECTED") == 0) {
        const char *why = json_str(order, "reject_reason");
        sb_appendf(sb, "rejected at execution%s%s", why[0] ? ": " : "", why);
    } else if (strcmp(status, "UNFILLED_NO_VWAP") == 0) {
        sb_appendf(sb, "not filled (the stock did not trade or was not tradable on the execution day)");
    } else if (strcmp(status, "PENDING") == 0) {
        sb_appendf(sb, "waiting to be executed");
    } else {
        sb_appendf(sb, "cancelled");
    }
}

static void append_recent_activity(sb_t *sb, const snapshot_inputs_t *in, const cJSON *orders,
                                   const cJSON *trades) {
    int recent = in->recent_days > 0 ? in->recent_days : SNAPSHOT_DEFAULT_RECENT_DAYS;
    sb_appendf(sb, "## Your recent decisions\n\n");

    int shown = 0;
    if (in->state_db != NULL && in->experiment_id != NULL && in->agent_id != NULL) {
        /* Never reach back into the warm-up period: no decision exists there. */
        int first = in->day_index - recent;
        if (first < in->first_backtest_index) first = in->first_backtest_index;
        for (int i = first; i < in->day_index; i++) {
            int64_t date = in->calendar[i];
            if (!backtest_decision_cache_is_done(in->state_db, in->experiment_id, in->agent_id, date)) continue;

            char date_buf[16];
            fmt_date(date, date_buf, sizeof(date_buf));
            pending_order_list_t decided;
            if (backtest_decision_cache_load(in->state_db, in->experiment_id, in->agent_id, date, &decided) != 0) {
                continue;
            }
            shown++;
            if (decided.count == 0) {
                char *note = backtest_decision_note_load(in->state_db, in->experiment_id, in->agent_id, date);
                if (note != NULL && note[0] != '\0') {
                    sb_appendf(sb, "%s: no orders. Your note: %s\n", date_buf, note);
                } else {
                    sb_appendf(sb, "%s: no orders.\n", date_buf);
                }
                free(note);
            }
            for (size_t k = 0; k < decided.count; k++) {
                const pending_order_t *o = &decided.orders[k];
                bool is_sell = (o->action == DECISION_ACTION_SELL);
                char client_order_id[192], shares_buf[32];
                backtest_make_client_order_id(client_order_id, sizeof(client_order_id), in->experiment_id,
                                              in->agent_id, date, o->ticker,
                                              is_sell ? ORDER_SIDE_SELL : ORDER_SIDE_BUY);
                fmt_commas((long long)o->shares, shares_buf, sizeof(shares_buf));
                sb_appendf(sb, "%s: %s %s %s x %s shares -- ", date_buf, is_sell ? "SELL" : "BUY", o->ticker,
                           o->market, shares_buf);
                append_order_outcome(sb, orders, client_order_id, trades, is_sell);
                if (o->reason != NULL && o->reason[0] != '\0') sb_appendf(sb, ". Your reason: %s", o->reason);
                sb_appendf(sb, "\n");
            }
            pending_order_list_free(&decided);
        }
    }
    if (shown == 0) {
        sb_appendf(sb, in->day_index == in->first_backtest_index
                           ? "This is your first decision day. You have no earlier decisions.\n"
                           : "No earlier decisions are on record.\n");
    }
    sb_appendf(sb, "\n");
}

/* ---- first backtest day ----------------------------------------------------------- */

/* "YYYY-MM-DD" -> YYYYMMDD; false unless the text is exactly that shape. */
static bool parse_iso_date(const char *s, int64_t *out) {
    if (s == NULL || strlen(s) != 10 || s[4] != '-' || s[7] != '-') return false;
    int64_t y = 0, m = 0, d = 0;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (s[i] < '0' || s[i] > '9') return false;
        int64_t digit = s[i] - '0';
        if (i < 4) y = y * 10 + digit;
        else if (i < 7) m = m * 10 + digit;
        else d = d * 10 + digit;
    }
    if (m < 1 || m > 12 || d < 1 || d > 31) return false;
    *out = y * 10000 + m * 100 + d;
    return true;
}

int snapshot_first_backtest_index(sqlite3 *market_db, const int64_t *calendar, int calendar_len,
                                  int64_t *out_start_date) {
    if (out_start_date) *out_start_date = 0;
    if (market_db == NULL || calendar == NULL || calendar_len <= 0) return -1;

    sqlite3_stmt *stmt = NULL;
    /* No meta table at all: a database from before warm-up existed. */
    if (sqlite3_prepare_v2(market_db, "SELECT value FROM market_sqlite_meta WHERE key = 'start';", -1, &stmt,
                           NULL) != SQLITE_OK) {
        return 0;
    }
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return rc == SQLITE_DONE ? 0 : -1;
    }
    int64_t start = 0;
    bool parsed = parse_iso_date((const char *)sqlite3_column_text(stmt, 0), &start);
    sqlite3_finalize(stmt);
    if (!parsed) return -1;
    if (out_start_date) *out_start_date = start;

    for (int i = 0; i < calendar_len; i++) {
        if (calendar[i] >= start) return i;
    }
    return -1;
}

/* ---- entry point ---------------------------------------------------------------- */

char *snapshot_build_text(const snapshot_inputs_t *in) {
    if (in == NULL || in->market_db == NULL || in->calendar == NULL || in->calendar_len <= 0 ||
        in->day_index < 0 || in->day_index >= in->calendar_len || in->first_backtest_index < 0 ||
        in->first_backtest_index > in->day_index) {
        return NULL;
    }
    int64_t today = in->calendar[in->day_index];
    int universe_size = in->universe_size > 0 ? in->universe_size : SNAPSHOT_DEFAULT_UNIVERSE_SIZE;
    if (universe_size > SNAPSHOT_MAX_UNIVERSE_SIZE) universe_size = SNAPSHOT_MAX_UNIVERSE_SIZE;

    /* The investment period is calendar[first_backtest_index ..]; price
     * history (warm-up included) starts at calendar[0]. */
    int period_day = in->day_index - in->first_backtest_index + 1;
    int period_len = in->calendar_len - in->first_backtest_index;

    sb_t sb = {NULL, 0, 0, 0};
    char today_buf[16], period_first_buf[16], history_first_buf[16], last_buf[16], next_buf[16];
    fmt_date(today, today_buf, sizeof(today_buf));
    fmt_date(in->calendar[in->first_backtest_index], period_first_buf, sizeof(period_first_buf));
    fmt_date(in->calendar[0], history_first_buf, sizeof(history_first_buf));
    fmt_date(in->calendar[in->calendar_len - 1], last_buf, sizeof(last_buf));

    sb_appendf(&sb, "Today is %s, after the market close. It is trading day %d of %d in your investment "
                    "period (%s to %s).\n",
               today_buf, period_day, period_len, period_first_buf, last_buf);
    if (in->day_index + 1 < in->calendar_len) {
        fmt_date(in->calendar[in->day_index + 1], next_buf, sizeof(next_buf));
        sb_appendf(&sb, "Orders you submit now are executed on %s at that day's VWAP.\n", next_buf);
    } else {
        sb_appendf(&sb, "This is the last day of the period. Orders submitted now will not be executed.\n");
    }
    /* The longest lookback is 60 trading days: with fewer than 60 days of
     * history before today, a stock that traded every day still shows n/a. */
    sb_appendf(&sb, "Price history starts on %s%s. Prices are not adjusted for dividends or splits. No news is "
                    "provided.\n\n",
               history_first_buf, in->day_index < LONGEST_LOOKBACK ? ", so some longer returns show n/a" : "");

    append_indices(&sb, in->market_db, today);

    /* Holdings first: they must appear in the stock table even when they
     * have dropped out of the most-active list. */
    position_row_t *positions = (position_row_t *)calloc(MAX_POSITIONS, sizeof(position_row_t));
    stock_t *stocks = (stock_t *)calloc((size_t)universe_size + MAX_POSITIONS, sizeof(stock_t));
    if (positions == NULL || stocks == NULL) {
        free(positions);
        free(stocks);
        free(sb.data);
        return NULL;
    }
    int num_positions = parse_positions(in->portfolio_json, positions, MAX_POSITIONS);

    /* The turnover window may reach into the warm-up period: that is
     * history, and only bars up to today are read. */
    int window_first = in->day_index - 19;
    if (window_first < 0) window_first = 0;
    int num_stocks = select_universe(in->market_db, in->calendar[window_first], today, universe_size, stocks);
    int num_universe = num_stocks;
    for (int i = 0; i < num_positions; i++) {
        bool present = false;
        for (int j = 0; j < num_stocks; j++) {
            if (strcmp(stocks[j].ticker, positions[i].ticker) == 0 &&
                strcmp(stocks[j].market, positions[i].market) == 0) {
                present = true;
                break;
            }
        }
        if (!present) fill_stock(in->market_db, &stocks[num_stocks++], positions[i].ticker, positions[i].market, today);
    }

    sb_appendf(&sb, "## Stocks\n\n");
    sb_appendf(&sb, "The %d most actively traded Taiwanese common stocks (by average daily turnover over the "
                    "last 20 trading days)%s. This is the set of stocks you receive data for.\n",
               num_universe, num_stocks > num_universe ? ", followed by your holdings that are not among them" : "");
    sb_appendf(&sb, "Returns are over the last 1, 5, 20 and 60 trading days. You can trade any whole number of "
                    "shares.\n\n");
    sb_appendf(&sb, "ticker | market | name | close | 1d | 5d | 20d | 60d | 20d high | 20d low | "
                    "volume vs 20d average\n");
    for (int i = 0; i < num_stocks; i++) append_stock_line(&sb, in->market_db, &stocks[i], today);
    if (num_stocks == 0) sb_appendf(&sb, "(no stock traded today)\n");
    sb_appendf(&sb, "\n");

    cJSON *orders = in->orders_json ? cJSON_Parse(in->orders_json) : NULL;
    cJSON *trades = in->trades_json ? cJSON_Parse(in->trades_json) : NULL;

    ledger_row_t *ledger = NULL;
    int num_ledger = parse_ledger(in->corporate_actions_json, today, &ledger);

    append_account(&sb, in, today, positions, num_positions, trades, ledger, num_ledger);
    append_corporate_actions(&sb, in, today, ledger, num_ledger);
    append_recent_activity(&sb, in, orders, trades);

    free(ledger);
    if (orders) cJSON_Delete(orders);
    if (trades) cJSON_Delete(trades);
    free(positions);
    free(stocks);

    if (sb.failed) {
        free(sb.data);
        return NULL;
    }
    /* Drop the trailing blank line; the caller adds its own spacing. */
    while (sb.len > 0 && sb.data[sb.len - 1] == '\n') sb.data[--sb.len] = '\0';
    return sb.data;
}
