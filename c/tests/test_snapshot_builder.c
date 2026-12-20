#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * test_snapshot_builder.c
 *
 * Offline tests for src/snapshot_builder.c. Both databases are in memory:
 * the market database uses the same CREATE TABLE statements as
 * python/etl/load_market_sqlite.py build_schema(), the state database is
 * created through the backtest_runner.h schema helpers, and the bank's
 * HTTP bodies are hand-written JSON in the shapes src/bank_api.c emits.
 *
 * Point-in-time design: today is T = calendar[T_IDX]. Every stock bar and
 * index row dated after T carries a value that appears nowhere else
 * (7,777.77 for stocks, 8,888.88 for Taiwan indices, 9,999.99 for US rows
 * dated T or later), and every state-DB row dated T or later carries a
 * *_SENTINEL string. assert_no_leak() checks that none of them, and no
 * date after T other than the next trading day and the period end, ever
 * reaches the rendered text.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sqlite3.h>

#include "backtest_runner.h"
#include "money.h"
#include "snapshot_builder.h"
#include "test_helpers.h"

#define N_DAYS 80
#define T_IDX 66
#define EXP_ID "exp1"
#define AGENT_ID "agent_a"

/* Price helpers: PX(cents) -> MONEY_SCALE-scaled value. */
#define PX(cents) ((int64_t)(cents) * (MONEY_SCALE / 100))
#define NTD(dollars) ((int64_t)(dollars) * MONEY_SCALE)

#define STOCK_AFTER_T PX(777777)  /* 7,777.77 */
#define TW_INDEX_AFTER_T PX(888888) /* 8,888.88 */
#define US_INDEX_AT_OR_AFTER_T PX(999999) /* 9,999.99 */
/* After T every stock trades 1 share a day except 9999, whose turnover
 * after T dwarfs everything: a universe query that reads past T ranks 9999
 * first (a uniform after-T volume would shift every stock equally and
 * leave the ranking unchanged). */
#define VOLUME_AFTER_T 1LL
#define VOLUME_9999_AFTER_T 999999999LL

static int64_t g_cal[N_DAYS];

/* ---- small utilities ------------------------------------------------------------ */

static int days_in_month(int y, int m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return d[m - 1];
}

/* Weekdays starting Monday 2026-01-05. T_IDX (66) is a Tuesday, so
 * calendar[T_IDX - 1] is also the calendar day right before T. */
static void build_calendar(void) {
    int y = 2026, m = 1, d = 5, wd = 0, n = 0;
    while (n < N_DAYS) {
        if (wd < 5) g_cal[n++] = (int64_t)y * 10000 + m * 100 + d;
        wd = (wd + 1) % 7;
        if (++d > days_in_month(y, m)) {
            d = 1;
            if (++m > 12) {
                m = 1;
                y++;
            }
        }
    }
}

/* "YYYY-MM-DD" for calendar[idx], from a small ring of static buffers. */
static const char *D(int idx) {
    static char ring[16][16];
    static int next = 0;
    char *out = ring[next];
    next = (next + 1) % 16;
    int64_t v = g_cal[idx];
    snprintf(out, 16, "%04lld-%02lld-%02lld", (long long)(v / 10000), (long long)((v / 100) % 100),
             (long long)(v % 100));
    return out;
}

static char *fmt(const char *f, ...) {
    static char ring[8][1024];
    static int next = 0;
    char *out = ring[next];
    next = (next + 1) % 8;
    va_list ap;
    va_start(ap, f);
    vsnprintf(out, 1024, f, ap);
    va_end(ap);
    return out;
}

typedef struct {
    char *data;
    size_t len, cap;
} buf_t;

static void buf_add(buf_t *b, const char *f, ...) {
    va_list ap, ap2;
    va_start(ap, f);
    va_copy(ap2, ap);
    int needed = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    T_ASSERT(needed >= 0);
    size_t need = (size_t)needed;
    if (b->len + need + 1 > b->cap) {
        size_t cap = (b->cap + need + 1) * 2;
        char *grown = (char *)realloc(b->data, cap);
        T_ASSERT(grown != NULL);
        b->data = grown;
        b->cap = cap;
    }
    vsnprintf(b->data + b->len, need + 1, f, ap2);
    va_end(ap2);
    b->len += need;
}

static void exec_ok(sqlite3 *db, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "SQL failed: %s\n%s\n", err ? err : "?", sql);
        sqlite3_free(err);
        exit(1);
    }
}

/* ---- text assertions ------------------------------------------------------------- */

static void dump_and_fail(const char *file, int line, const char *what, const char *needle, const char *text) {
    fprintf(stderr, "ASSERT FAILED %s:%d: %s [%s]\n--- snapshot text ---\n%s\n---------------------\n", file,
            line, what, needle, text ? text : "(null)");
    exit(1);
}

/* Offset of a line that equals `line` exactly, or -1. */
static long line_offset(const char *text, const char *line) {
    size_t n = strlen(line);
    for (const char *p = text; (p = strstr(p, line)) != NULL; p++) {
        bool starts = (p == text) || p[-1] == '\n';
        bool ends = p[n] == '\n' || p[n] == '\0';
        if (starts && ends) return (long)(p - text);
    }
    return -1;
}

/* Offset of a line that starts with `prefix`, or -1. */
static long prefix_offset(const char *text, const char *prefix) {
    for (const char *p = text; (p = strstr(p, prefix)) != NULL; p++) {
        if (p == text || p[-1] == '\n') return (long)(p - text);
    }
    return -1;
}

#define T_CONTAINS(text, needle)                                                                 \
    do {                                                                                         \
        if (strstr((text), (needle)) == NULL) dump_and_fail(__FILE__, __LINE__, "missing", (needle), (text)); \
    } while (0)
#define T_NOT_CONTAINS(text, needle)                                                                   \
    do {                                                                                               \
        if (strstr((text), (needle)) != NULL) dump_and_fail(__FILE__, __LINE__, "unexpected", (needle), (text)); \
    } while (0)
#define T_LINE(text, line)                                                                                  \
    do {                                                                                                    \
        if (line_offset((text), (line)) < 0) dump_and_fail(__FILE__, __LINE__, "no such line", (line), (text)); \
    } while (0)
#define T_NO_LINE_PREFIX(text, prefix)                                                                         \
    do {                                                                                                       \
        if (prefix_offset((text), (prefix)) >= 0) dump_and_fail(__FILE__, __LINE__, "unexpected line", (prefix), (text)); \
    } while (0)
/* Lines starting with prefix a and prefix b both exist and a comes first. */
#define T_ORDER(text, a, b)                                                                               \
    do {                                                                                                  \
        long _oa = prefix_offset((text), (a)), _ob = prefix_offset((text), (b));                          \
        if (_oa < 0) dump_and_fail(__FILE__, __LINE__, "no line starting with", (a), (text));             \
        if (_ob < 0) dump_and_fail(__FILE__, __LINE__, "no line starting with", (b), (text));             \
        if (_oa >= _ob) dump_and_fail(__FILE__, __LINE__, "wrong order, expected before", (a), (text));   \
    } while (0)

static bool utf8_valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int extra;
        if (*p < 0x80) extra = 0;
        else if ((*p & 0xE0) == 0xC0) extra = 1;
        else if ((*p & 0xF0) == 0xE0) extra = 2;
        else if ((*p & 0xF8) == 0xF0) extra = 3;
        else return false;
        p++;
        for (int i = 0; i < extra; i++, p++) {
            if ((*p & 0xC0) != 0x80) return false;
        }
    }
    return true;
}

/* Nothing dated after T may reach the text. The next trading day (where
 * orders execute) and the period end are calendar facts known in advance. */
static void assert_no_leak(const char *text, int day_index) {
    static const char *SENTINELS[] = {
        "7,777.77", "7,777,770", "8,888.88", "9,999.99", "444,444,444", "FUTURE_SENTINEL", "TODAY_SENTINEL",
        "OLD_NOTE_SENTINEL", "台積電新名",
    };
    for (size_t i = 0; i < sizeof(SENTINELS) / sizeof(SENTINELS[0]); i++) T_NOT_CONTAINS(text, SENTINELS[i]);
    for (int i = day_index + 2; i < N_DAYS - 1; i++) T_NOT_CONTAINS(text, D(i));
    T_ASSERT(utf8_valid(text));
}

/* ---- market database ------------------------------------------------------------- */

/* Same statements as python/etl/load_market_sqlite.py build_schema(). */
static const char *MARKET_SCHEMA_SQL =
    "CREATE TABLE market_daily_bars ("
    "    ticker          TEXT NOT NULL,"
    "    market          TEXT NOT NULL,"
    "    trade_date      INTEGER NOT NULL,"
    "    open            INTEGER,"
    "    high            INTEGER,"
    "    low             INTEGER,"
    "    close           INTEGER,"
    "    volume          INTEGER,"
    "    vwap            INTEGER,"
    "    is_suspended    INTEGER NOT NULL DEFAULT 0,"
    "    is_delisted     INTEGER NOT NULL DEFAULT 0,"
    "    PRIMARY KEY (ticker, market, trade_date)"
    ");"
    "CREATE INDEX idx_bars_ticker_date ON market_daily_bars(ticker, market, trade_date);"
    "CREATE TABLE tradable_universe ("
    "    ticker          TEXT NOT NULL,"
    "    market          TEXT NOT NULL,"
    "    effective_from  INTEGER NOT NULL,"
    "    effective_to    INTEGER NOT NULL DEFAULT 99999999,"
    "    is_active       INTEGER NOT NULL DEFAULT 1,"
    "    PRIMARY KEY (ticker, market, effective_from)"
    ");"
    "CREATE INDEX idx_universe_ticker ON tradable_universe(ticker, market);"
    "CREATE TABLE trading_calendar ("
    "    market          TEXT NOT NULL,"
    "    trade_date      INTEGER NOT NULL,"
    "    is_trading_day  INTEGER NOT NULL,"
    "    PRIMARY KEY (market, trade_date)"
    ");"
    "CREATE TABLE market_indices ("
    "    index_code              TEXT NOT NULL,"
    "    market                  TEXT NOT NULL,"
    "    trade_date              INTEGER NOT NULL,"
    "    open                    INTEGER,"
    "    high                    INTEGER,"
    "    low                     INTEGER,"
    "    close                   INTEGER,"
    "    published_at            TEXT,"
    "    point_in_time_ready     INTEGER NOT NULL DEFAULT 0,"
    "    PRIMARY KEY (index_code, market, trade_date)"
    ");"
    "CREATE INDEX idx_bars_date ON market_daily_bars(trade_date);"
    "CREATE TABLE market_sqlite_meta ("
    "    key     TEXT PRIMARY KEY,"
    "    value   TEXT NOT NULL"
    ");";

static const char *SECURITIES_SCHEMA_SQL =
    "CREATE TABLE securities ("
    "    ticker          TEXT NOT NULL,"
    "    market          TEXT NOT NULL,"
    "    name            TEXT NOT NULL,"
    "    valid_from      INTEGER NOT NULL,"
    "    valid_to        INTEGER NOT NULL,"
    "    PRIMARY KEY (ticker, market, valid_from)"
    ");";

static void add_bar(sqlite3 *db, const char *ticker, const char *market, int idx, int64_t close, int64_t high,
                    int64_t low, int64_t volume, int suspended) {
    sqlite3_stmt *st = NULL;
    T_ASSERT(sqlite3_prepare_v2(db,
                                "INSERT INTO market_daily_bars (ticker, market, trade_date, open, high, low, close, "
                                "volume, vwap, is_suspended, is_delisted) VALUES (?,?,?,?,?,?,?,?,?,?,0);",
                                -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, g_cal[idx]);
    sqlite3_bind_int64(st, 4, close);
    sqlite3_bind_int64(st, 5, high);
    sqlite3_bind_int64(st, 6, low);
    sqlite3_bind_int64(st, 7, close);
    sqlite3_bind_int64(st, 8, volume);
    sqlite3_bind_int64(st, 9, close);
    sqlite3_bind_int(st, 10, suspended);
    T_ASSERT(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}

/* Flat bar (high = low = close); after T it is replaced by the sentinel. */
static void add_flat(sqlite3 *db, const char *ticker, const char *market, int idx, int64_t close, int64_t volume) {
    if (idx > T_IDX) {
        add_bar(db, ticker, market, idx, STOCK_AFTER_T, STOCK_AFTER_T, STOCK_AFTER_T, VOLUME_AFTER_T, 0);
    } else {
        add_bar(db, ticker, market, idx, close, close, close, volume, 0);
    }
}

static void add_index(sqlite3 *db, const char *code, const char *market, int idx, int64_t close) {
    sqlite3_stmt *st = NULL;
    T_ASSERT(sqlite3_prepare_v2(db,
                                "INSERT INTO market_indices (index_code, market, trade_date, open, high, low, close, "
                                "published_at, point_in_time_ready) VALUES (?,?,?,?,?,?,?,NULL,0);",
                                -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, code, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, g_cal[idx]);
    sqlite3_bind_int64(st, 4, close);
    sqlite3_bind_int64(st, 5, close);
    sqlite3_bind_int64(st, 6, close);
    sqlite3_bind_int64(st, 7, close);
    T_ASSERT(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}

static void add_name(sqlite3 *db, const char *ticker, const char *market, const char *name, int64_t from,
                     int64_t to) {
    sqlite3_stmt *st = NULL;
    T_ASSERT(sqlite3_prepare_v2(db,
                                "INSERT INTO securities (ticker, market, name, valid_from, valid_to) "
                                "VALUES (?,?,?,?,?);",
                                -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, market, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, name, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, from);
    sqlite3_bind_int64(st, 5, to);
    T_ASSERT(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}

static int64_t close_2330(int i) {
    switch (i) {
        case 66: return PX(100000); /* T: 1,000.00 */
        case 65: return PX(80000);  /* 1d base */
        case 61: return PX(125000); /* 5d base, also the 20d high */
        case 46: return PX(50000);  /* 20d base, one bar before the 20-bar window */
        case 6: return PX(40000);   /* 60d base */
        default: return PX(90000);
    }
}

static int64_t close_taiex(int i) {
    switch (i) {
        case 66: return PX(2000000);
        case 65: return PX(1900000);
        case 61: return PX(1600000);
        case 46: return PX(2500000);
        case 6: return PX(1000000);
        default: return PX(1800000);
    }
}

static const int64_t CLOSE_5555[] = {PX(5000), PX(5200), PX(5400), PX(5600), PX(4800), PX(6000)}; /* idx 61..66 */

/*
 * Stocks (turnover = close x volume over the 20-bar window idx 47..66):
 *   2330 TWSE  ~1.9e10 shaped closes, returns 1d/5d/20d/60d exact
 *   2317 TWSE   6.9e9  (5e9 of it on idx 47, the first window bar)
 *   2603 TWSE   4.0e9  starts at idx 7: 60 bars <= T, so 60d is n/a
 *   3333 TWSE   3.0e8  only one traded bar in the window (on T): ranks
 *                      above 2603 if the average skipped no-trade days
 *   5555 TPEX   3.8e6  listed at idx 61: 1d/5d only
 *   4444 TWSE   2.0e6  huge turnover up to idx 46, one bar before the window
 *   9999 TWSE   2.0e5  huge turnover only after T
 *   1101 TWSE   8.0e9  suspended on T            -> excluded
 *   1102 TWSE  ~1e11   no bar on T              -> excluded
 *   6666 TWSE  tiny    last bar idx 63          -> excluded, held
 */
static sqlite3 *market_db_create(bool with_securities) {
    sqlite3 *db = NULL;
    T_ASSERT(sqlite3_open(":memory:", &db) == SQLITE_OK);
    exec_ok(db, MARKET_SCHEMA_SQL);
    if (with_securities) exec_ok(db, SECURITIES_SCHEMA_SQL);
    exec_ok(db, "BEGIN;");

    for (int i = 0; i < N_DAYS; i++) {
        if (i > T_IDX) {
            add_bar(db, "2330", "TWSE", i, STOCK_AFTER_T, STOCK_AFTER_T, STOCK_AFTER_T, VOLUME_AFTER_T, 0);
        } else {
            int64_t c = close_2330(i);
            int64_t vol = (i == T_IDX) ? 2000000 : (i == 45 ? 50000000 : 1000000);
            add_bar(db, "2330", "TWSE", i, c, c + PX(500), c - PX(500), vol, 0);
        }
        add_flat(db, "2317", "TWSE", i, PX(10000), i == 47 ? 50000000 : 1000000);
        if (i >= 7) add_flat(db, "2603", "TWSE", i, PX(20000), 1000000);
        if (i <= 40 || i >= T_IDX) add_flat(db, "3333", "TWSE", i, PX(15000), i == T_IDX ? 2000000 : 1000000);
        if (i >= 61 && i <= T_IDX) {
            add_flat(db, "5555", "TPEX", i, CLOSE_5555[i - 61], i == T_IDX ? 20000 : 10000);
        } else if (i > T_IDX) {
            add_flat(db, "5555", "TPEX", i, 0, 0);
        }
        add_flat(db, "4444", "TWSE", i, PX(10000), i <= 46 ? 100000000 : 1000);
        if (i > T_IDX) {
            add_bar(db, "9999", "TWSE", i, STOCK_AFTER_T, STOCK_AFTER_T, STOCK_AFTER_T, VOLUME_9999_AFTER_T, 0);
        } else {
            add_flat(db, "9999", "TWSE", i, PX(1000), 1000);
        }
        if (i == T_IDX) {
            add_bar(db, "1101", "TWSE", i, PX(4500), PX(4500), PX(4500), 10000000, 1); /* suspended on T */
        } else {
            add_flat(db, "1101", "TWSE", i, PX(4000), 10000000);
        }
        if (i != T_IDX) add_flat(db, "1102", "TWSE", i, PX(10000), 100000000);
        if (i <= 63 || i > T_IDX) add_flat(db, "6666", "TWSE", i, 555050 /* 55.505 */, 1000);

        if (i > T_IDX) {
            add_index(db, "TWSE:TAIEX", "TWSE", i, TW_INDEX_AFTER_T);
            add_index(db, "TPEX:OTC", "TPEX", i, TW_INDEX_AFTER_T);
        } else {
            add_index(db, "TWSE:TAIEX", "TWSE", i, close_taiex(i));
            /* Exactly 20 rows <= T: the 20-day return needs 21. */
            if (i >= 47) add_index(db, "TPEX:OTC", "TPEX", i, PX(50000));
        }
        /* US rows dated T or later have not closed at Taiwan's close on T. */
        if (i >= T_IDX) {
            add_index(db, "^GSPC", "US", i, US_INDEX_AT_OR_AFTER_T);
            add_index(db, "^VIX", "US", i, US_INDEX_AT_OR_AFTER_T);
        } else {
            add_index(db, "^GSPC", "US", i, i == T_IDX - 1 ? PX(600000) : PX(500000));
        }
    }

    if (with_securities) {
        add_name(db, "2330", "TWSE", "台積電", 0, g_cal[70]);
        add_name(db, "2330", "TWSE", "台積電新名", g_cal[70], 99999999); /* renamed after T */
        add_name(db, "2317", "TWSE", "鴻海", 0, 99999999);
        add_name(db, "2603", "TWSE", "長榮", 0, 99999999);
        add_name(db, "3333", "TWSE", "間歇股", 0, 99999999);
        add_name(db, "5555", "TPEX", "新股", g_cal[61], 99999999);
        add_name(db, "4444", "TWSE", "舊熱門", 0, 99999999);
        add_name(db, "9999", "TWSE", "未來股", 0, 99999999);
        add_name(db, "1101", "TWSE", "台泥", 0, 99999999);
        add_name(db, "1102", "TWSE", "亞泥", 0, 99999999);
        add_name(db, "6666", "TWSE", "冷門股", 0, 99999999);
    }
    exec_ok(db, "COMMIT;");
    return db;
}

/* ---- state database ------------------------------------------------------------- */

static void store_decision(sqlite3 *st, int idx, pending_order_t *orders, size_t n) {
    pending_order_list_t list;
    list.orders = orders;
    list.count = n;
    T_ASSERT(backtest_decision_cache_store(st, EXP_ID, AGENT_ID, g_cal[idx], &list) == 0);
}

static void store_hold(sqlite3 *st, int idx, const char *note) {
    store_decision(st, idx, NULL, 0);
    if (note) T_ASSERT(backtest_decision_note_store(st, EXP_ID, AGENT_ID, g_cal[idx], note) == 0);
}

static sqlite3 *state_db_create(void) {
    sqlite3 *st = NULL;
    T_ASSERT(sqlite3_open(":memory:", &st) == SQLITE_OK);
    T_ASSERT(backtest_decision_cache_ensure_schema(st) == 0);
    T_ASSERT(backtest_notes_ensure_schema(st) == 0);

    store_hold(st, 59, "OLD_NOTE_SENTINEL"); /* older than recent_days */
    store_hold(st, 60, NULL);
    store_hold(st, 61, "waiting for a pullback");

    pending_order_t d62[] = {{"TWSE", "2330", DECISION_ACTION_BUY, 1000, "strong momentum"}};
    store_decision(st, 62, d62, 1);
    pending_order_t d63[] = {{"TWSE", "2317", DECISION_ACTION_SELL, 1000, "take profit"},
                             {"TWSE", "2603", DECISION_ACTION_BUY, 1000, "diversify"}};
    store_decision(st, 63, d63, 2);
    pending_order_t d64[] = {{"TPEX", "5555", DECISION_ACTION_BUY, 1000, "new listing"},
                             {"TWSE", "6666", DECISION_ACTION_SELL, 1000, "cut loss"},
                             {"TWSE", "1101", DECISION_ACTION_BUY, 1000, "cheap"}};
    store_decision(st, 64, d64, 3);
    pending_order_t d65[] = {{"TWSE", "2603", DECISION_ACTION_BUY, 2000, "retry"}};
    store_decision(st, 65, d65, 1);

    /* Today's and a later day's decisions must never show up. */
    pending_order_t d66[] = {{"TWSE", "9999", DECISION_ACTION_BUY, 1000, "TODAY_SENTINEL"}};
    store_decision(st, T_IDX, d66, 1);
    store_hold(st, 67, "FUTURE_SENTINEL");
    return st;
}

/* ---- bank bodies --------------------------------------------------------------- */

static const char *ACCOUNT_JSON =
    "{\"account_id\":\"agent_a\",\"cash_balance_scaled\":70000005000,\"available_cash_scaled\":65000000000,"
    "\"holdings_market_value_scaled\":4444444440000,\"total_equity_scaled\":4444444440000,"
    "\"realized_pnl_scaled\":-123455000,\"unrealized_pnl_scaled\":4444444440000}";

static const char *PORTFOLIO_JSON =
    "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":11000000},"
    "{\"ticker\":\"6666\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":499940},"
    "{\"ticker\":\"1101\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":400000}]";

static void add_order(buf_t *b, int64_t order_id, int idx, const char *ticker, const char *market, bool sell,
                      int64_t shares, const char *status, const char *reject_reason) {
    char coid[192];
    backtest_make_client_order_id(coid, sizeof(coid), EXP_ID, AGENT_ID, g_cal[idx], ticker,
                                  sell ? ORDER_SIDE_SELL : ORDER_SIDE_BUY);
    buf_add(b,
            "%s{\"order_id\":%lld,\"client_order_id\":\"%s\",\"ticker\":\"%s\",\"market\":\"%s\",\"side\":\"%s\","
            "\"shares\":%lld,\"trade_date\":%lld,\"settlement_date\":%lld,\"status\":\"%s\",\"reject_reason\":\"%s\"}",
            b->len > 1 ? "," : "", (long long)order_id, coid, ticker, market, sell ? "SELL" : "BUY",
            (long long)shares, (long long)g_cal[idx], (long long)g_cal[idx + 1], status, reject_reason);
}

static void add_trade(buf_t *b, int64_t order_id, int settle_idx, const char *ticker, const char *market, bool sell,
                      int64_t shares, int64_t price, int64_t commission, int64_t tax, int64_t realized) {
    int64_t gross = shares * price;
    buf_add(b,
            "%s{\"trade_id\":%lld,\"order_id\":%lld,\"ticker\":\"%s\",\"market\":\"%s\",\"side\":\"%s\","
            "\"shares\":%lld,\"execution_price_scaled\":%lld,\"gross_amount_scaled\":%lld,"
            "\"commission_scaled\":%lld,\"tax_scaled\":%lld,\"net_cash_delta_scaled\":%lld,"
            "\"realized_pnl_delta_scaled\":%lld,\"settlement_date\":%lld}",
            b->len > 1 ? "," : "", (long long)(order_id + 1000), (long long)order_id, ticker, market,
            sell ? "SELL" : "BUY", (long long)shares, (long long)price, (long long)gross, (long long)commission,
            (long long)tax, (long long)(sell ? gross - commission - tax : -(gross + commission)),
            (long long)realized, (long long)g_cal[settle_idx]);
}

static char *orders_json_create(void) {
    buf_t b = {NULL, 0, 0};
    buf_add(&b, "[");
    add_order(&b, 1, 9, "2330", "TWSE", false, 1000, "FILLED", "");
    add_order(&b, 2, 19, "2330", "TWSE", true, 1000, "FILLED", "");
    add_order(&b, 3, 39, "2330", "TWSE", false, 1000, "FILLED", "");
    add_order(&b, 4, 4, "2317", "TWSE", false, 1000, "FILLED", "");
    add_order(&b, 5, 29, "6666", "TWSE", false, 2000, "FILLED", "");
    add_order(&b, 10, 62, "2330", "TWSE", false, 1000, "FILLED", "");
    add_order(&b, 11, 63, "2317", "TWSE", true, 1000, "FILLED", "");
    add_order(&b, 12, 63, "2603", "TWSE", false, 1000, "REJECTED", "INSUFFICIENT_CASH");
    add_order(&b, 13, 64, "5555", "TPEX", false, 1000, "UNFILLED_NO_VWAP", "");
    add_order(&b, 14, 64, "1101", "TWSE", false, 1000, "FILLED", "");
    add_order(&b, 15, 65, "2603", "TWSE", false, 2000, "PENDING", "");
    buf_add(&b, "]");
    return b.data;
}

/* Deliberately not in date order: GET /trades/me does not promise one.
 * 2330: bought d10, sold out d20, bought again d40, topped up d63, so the
 * current position was opened on d40. Walking in array order instead of
 * date order would give d10. */
static char *trades_json_create(bool with_future_trades) {
    buf_t b = {NULL, 0, 0};
    buf_add(&b, "[");
    add_trade(&b, 3, 40, "2330", "TWSE", false, 1000, PX(90000), NTD(1283), 0, 0);
    add_trade(&b, 2, 20, "2330", "TWSE", true, 1000, PX(90000), NTD(1283), NTD(2700), NTD(10000));
    add_trade(&b, 1, 10, "2330", "TWSE", false, 1000, PX(90000), NTD(1283), 0, 0);
    add_trade(&b, 10, 63, "2330", "TWSE", false, 1000, PX(105000), NTD(1496), 0, 0);
    add_trade(&b, 11, 64, "2317", "TWSE", true, 1000, PX(10100), NTD(143), NTD(303), NTD(1000));
    add_trade(&b, 4, 5, "2317", "TWSE", false, 1000, PX(10000), NTD(143), 0, 0);
    add_trade(&b, 5, 30, "6666", "TWSE", false, 2000, 499940, NTD(142), 0, 0);
    add_trade(&b, 14, 65, "1101", "TWSE", false, 1000, PX(4000), NTD(57), 0, 0);
    if (with_future_trades) {
        /* Records a later bank state would hold: sold out after T and
         * bought back. As of T the position was still opened on d40. */
        add_trade(&b, 20, 70, "2330", "TWSE", true, 2000, PX(95000), NTD(2000), NTD(5700), NTD(5000));
        add_trade(&b, 21, 72, "2330", "TWSE", false, 1000, PX(96000), NTD(1368), 0, 0);
    }
    buf_add(&b, "]");
    return b.data;
}

/* ---- fixture ------------------------------------------------------------------- */

typedef struct {
    sqlite3 *market;
    sqlite3 *state;
    char *orders;
    char *trades;
    char *ledger;  /* GET /corporate-actions/me body built by a test, or NULL */
    char *account; /* GET /account/me body built by a test, or NULL */
    snapshot_inputs_t in;
} fixture_t;

static void fixture_init(fixture_t *f) {
    memset(f, 0, sizeof(*f));
    f->market = market_db_create(true);
    f->state = state_db_create();
    f->orders = orders_json_create();
    f->trades = trades_json_create(false);
    f->in.market_db = f->market;
    f->in.state_db = f->state;
    f->in.experiment_id = EXP_ID;
    f->in.agent_id = AGENT_ID;
    f->in.calendar = g_cal;
    f->in.calendar_len = N_DAYS;
    f->in.day_index = T_IDX;
    f->in.account_json = ACCOUNT_JSON;
    f->in.portfolio_json = PORTFOLIO_JSON;
    f->in.orders_json = f->orders;
    f->in.trades_json = f->trades;
    f->in.universe_size = 0;
    f->in.recent_days = 6;
    f->in.initial_cash_scaled = NTD(10000000);
}

static void fixture_free(fixture_t *f) {
    sqlite3_close(f->market);
    if (f->state) sqlite3_close(f->state);
    free(f->orders);
    free(f->trades);
    free(f->ledger);
    free(f->account);
}

static char *build(const snapshot_inputs_t *in) {
    char *text = snapshot_build_text(in);
    T_ASSERT(text != NULL);
    return text;
}

/* ---- 1. stock bars ----------------------------------------------------------------- */

static void test_stock_bars_and_returns(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    T_LINE(text, "ticker | market | name | close | 1d | 5d | 20d | 60d | 20d high | 20d low | "
                 "volume vs 20d average");
    /* 20d high/low come from the 20 bars idx 47..66: idx 46's low of
     * 495.00 must not be included. */
    T_LINE(text, "2330 | TWSE | 台積電 | 1,000.00 | +25.00% | -20.00% | +100.00% | +150.00% | 1,255.00 | "
                 "795.00 | 2.00x");
    T_NOT_CONTAINS(text, "495.00");
    /* 60 bars <= T: the 60-day return needs 61. */
    T_LINE(text, "2603 | TWSE | 長榮 | 200.00 | +0.00% | +0.00% | +0.00% | n/a | 200.00 | 200.00 | 1.00x");
    /* Six bars: 1d and 5d only; volume ratio uses the 5 earlier days. */
    T_LINE(text, "5555 | TPEX | 新股 | 60.00 | +25.00% | +20.00% | n/a | n/a | 60.00 | 48.00 | 2.00x");
    T_LINE(text, "2317 | TWSE | 鴻海 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.29x");

    /* The current name, not the one valid only after T. */
    T_CONTAINS(text, "| 台積電 |");

    /* Header facts. */
    T_CONTAINS(text, fmt("Today is %s, after the market close. It is trading day 67 of 80 in your investment "
                         "period (%s to %s).",
                         D(T_IDX), D(0), D(N_DAYS - 1)));
    T_CONTAINS(text, fmt("Orders you submit now are executed on %s at that day's VWAP.", D(T_IDX + 1)));
    T_ASSERT(text[strlen(text) - 1] != '\n');
    free(text);
    fixture_free(&f);
}

/* ---- 2. indices ------------------------------------------------------------------- */

static void test_indices_point_in_time(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    T_LINE(text, "  TAIEX (TWSE weighted index): 20,000.00 | 1d +5.26% | 5d +25.00% | 20d -20.00% | 60d +100.00%");
    T_LINE(text, "  TPEx index (OTC market): 500.00 | 1d +0.00% | 5d +0.00% | 20d n/a | 60d n/a");
    /* The US row dated T (9,999.99) is excluded; the row dated T-1 is used. */
    T_LINE(text, fmt("United States, latest session that had closed before today's Taiwan session (%s):",
                     D(T_IDX - 1)));
    T_LINE(text, "  S&P 500: 6,000.00 | 1d +20.00% | 5d +20.00% | 20d +20.00% | 60d +20.00%");
    /* ^VIX only has rows dated T or later: no line at all. */
    T_NO_LINE_PREFIX(text, "  VIX:");
    T_NO_LINE_PREFIX(text, "  Nasdaq Composite:");
    free(text);

    /* Taiwan index without a row on T: the older close is labelled. */
    exec_ok(f.market, fmt("DELETE FROM market_indices WHERE index_code = 'TWSE:TAIEX' AND trade_date = %lld;",
                          (long long)g_cal[T_IDX]));
    text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, fmt("  TAIEX (TWSE weighted index): 19,000.00 | 1d +5.56%% | 5d +5.56%% | 20d +5.56%% | "
                     "60d +5.56%% | last close is from %s",
                     D(T_IDX - 1)));
    free(text);
    fixture_free(&f);
}

/* ---- 3. universe ------------------------------------------------------------------ */

static void test_universe_selection(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    T_CONTAINS(text, "The 7 most actively traded Taiwanese common stocks (by average daily turnover over the "
                     "last 20 trading days), followed by your holdings that are not among them.");
    T_ORDER(text, "2330 | ", "2317 | ");
    T_ORDER(text, "2317 | ", "2603 | "); /* 2317 leads only because of idx 47, the window's first bar */
    T_ORDER(text, "2603 | ", "3333 | "); /* 3333 traded once in the window: its average counts the idle days */
    T_ORDER(text, "3333 | ", "5555 | ");
    T_ORDER(text, "5555 | ", "4444 | "); /* 4444's turnover ends at idx 46, outside the window */
    T_ORDER(text, "4444 | ", "9999 | "); /* 9999's turnover is after T */
    T_NO_LINE_PREFIX(text, "1102 | ");   /* no bar on T */
    /* Holdings outside the universe follow it, in portfolio order. */
    T_ORDER(text, "9999 | ", "6666 | ");
    T_ORDER(text, "6666 | ", "1101 | ");
    free(text);

    /* universe_size limits the count; no holdings to append here. */
    f.in.universe_size = 3;
    f.in.portfolio_json = "[]";
    text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_CONTAINS(text, "The 3 most actively traded Taiwanese common stocks (by average daily turnover over the "
                     "last 20 trading days). This is the set");
    T_ORDER(text, "2330 | ", "2317 | ");
    T_ORDER(text, "2317 | ", "2603 | ");
    T_NO_LINE_PREFIX(text, "3333 | ");
    T_NO_LINE_PREFIX(text, "9999 | ");
    T_NO_LINE_PREFIX(text, "1101 | "); /* suspended on T and not held */
    T_NO_LINE_PREFIX(text, "6666 | ");
    free(text);

    /* An oversized request is capped, not an error. */
    f.in.universe_size = 100000;
    text = build(&f.in);
    T_CONTAINS(text, "The 7 most actively traded");
    free(text);
    fixture_free(&f);
}

/* ---- 4. held stocks outside the universe ----------------------------------------------- */

static void test_holdings_outside_universe(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, fmt("6666 | TWSE | 冷門股 | 55.51 | +0.00%% | +0.00%% | +0.00%% | +0.00%% | 55.51 | 55.51 | "
                     "1.00x | did not trade today, last close is from %s",
                     D(63)));
    T_LINE(text, "1101 | TWSE | 台泥 | 45.00 | +12.50% | +12.50% | +12.50% | +12.50% | 45.00 | 40.00 | 1.00x");
    free(text);

    /* A held stock with no bar at all up to T. */
    f.in.portfolio_json = "[{\"ticker\":\"7777\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":100000}]";
    text = build(&f.in);
    T_LINE(text, "7777 | TWSE |  | no price history yet");
    free(text);
    fixture_free(&f);
}

/* ---- 5. account ------------------------------------------------------------------ */

static void test_account_section(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    T_LINE(text, "Cash: NT$7,000,001"); /* 7,000,000.5 rounds half up */
    T_LINE(text, "Cash available for new orders: NT$6,500,000");
    T_LINE(text, "Stock holdings at today's close: NT$2,156,010");
    T_LINE(text, "Total account value: NT$9,156,011 (-8.44% since the start; starting capital NT$10,000,000)");
    T_LINE(text, "Realized P&L so far: -NT$12,346 | Unrealized P&L on current holdings: -NT$183,978");
    T_LINE(text, fmt("  2330 TWSE 台積電: 2,000 shares | average cost 1,100.00 | today's close 1,000.00 | "
                     "unrealized -NT$200,000 (-9.09%%) | held since %s (26 trading days)",
                     D(40)));
    T_LINE(text, fmt("  6666 TWSE 冷門股: 2,000 shares | average cost 49.99 | last close 55.51 (from %s, did not "
                     "trade today) | unrealized +NT$11,022 (+11.02%%) | held since %s (36 trading days)",
                     D(63), D(30)));
    T_LINE(text, fmt("  1101 TWSE 台泥: 1,000 shares | average cost 40.00 | today's close 45.00 | "
                     "unrealized +NT$5,000 (+12.50%%) | held since %s (1 trading day)",
                     D(65)));
    T_NOT_CONTAINS(text, "Holdings: none");
    free(text);

    /* No holdings; available cash equal to cash is not repeated; no
     * starting capital given. */
    f.in.portfolio_json = "[]";
    f.in.account_json = "{\"cash_balance_scaled\":100000000000,\"available_cash_scaled\":100000000000,"
                        "\"realized_pnl_scaled\":0}";
    f.in.initial_cash_scaled = 0;
    text = build(&f.in);
    T_LINE(text, "Holdings: none. The whole account is in cash.");
    T_LINE(text, "Cash: NT$10,000,000");
    T_NOT_CONTAINS(text, "Cash available for new orders");
    T_LINE(text, "Stock holdings at today's close: NT$0");
    T_LINE(text, "Total account value: NT$10,000,000");
    T_LINE(text, "Realized P&L so far: +NT$0 | Unrealized P&L on current holdings: +NT$0");
    free(text);

    /* available_cash_scaled missing: not reported as NT$0. */
    f.in.account_json = "{\"cash_balance_scaled\":100000000000,\"realized_pnl_scaled\":0}";
    text = build(&f.in);
    T_NOT_CONTAINS(text, "Cash available for new orders");
    free(text);

    /* Trades unavailable: positions still listed, without "held since". */
    f.in.account_json = ACCOUNT_JSON;
    f.in.portfolio_json = PORTFOLIO_JSON;
    f.in.trades_json = NULL;
    text = build(&f.in);
    T_CONTAINS(text, "  2330 TWSE 台積電: 2,000 shares");
    T_NOT_CONTAINS(text, "held since");
    free(text);
    fixture_free(&f);
}

/* ---- 6. recent decisions -------------------------------------------------------------- */

static void test_recent_decisions(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    T_LINE(text, fmt("%s: no orders.", D(60)));
    T_LINE(text, fmt("%s: no orders. Your note: waiting for a pullback", D(61)));
    T_LINE(text, fmt("%s: BUY 2330 TWSE x 1,000 shares -- filled on %s at 1,050.00 (fees and tax NT$1,496). "
                     "Your reason: strong momentum",
                     D(62), D(63)));
    T_LINE(text, fmt("%s: SELL 2317 TWSE x 1,000 shares -- filled on %s at 101.00 (fees and tax NT$446), "
                     "realized P&L +NT$1,000. Your reason: take profit",
                     D(63), D(64)));
    T_LINE(text, fmt("%s: BUY 2603 TWSE x 1,000 shares -- rejected at execution: INSUFFICIENT_CASH. "
                     "Your reason: diversify",
                     D(63)));
    T_LINE(text, fmt("%s: BUY 5555 TPEX x 1,000 shares -- not filled (the stock did not trade or was not tradable "
                     "on the execution day). Your reason: new listing",
                     D(64)));
    T_LINE(text, fmt("%s: SELL 6666 TWSE x 1,000 shares -- not accepted by the broker (for example: not tradable "
                     "that day, or a buy and sell of the same stock on the same day). Your reason: cut loss",
                     D(64)));
    T_LINE(text, fmt("%s: BUY 1101 TWSE x 1,000 shares -- filled on %s at 40.00 (fees and tax NT$57). "
                     "Your reason: cheap",
                     D(64), D(65)));
    T_LINE(text, fmt("%s: BUY 2603 TWSE x 2,000 shares -- waiting to be executed. Your reason: retry", D(65)));
    T_ORDER(text, fmt("%s: no orders.", D(60)), fmt("%s: BUY 2603 TWSE x 2,000", D(65)));
    T_NOT_CONTAINS(text, D(59)); /* recent_days = 6 shows idx 60..65 only */
    free(text);

    /* Default window (5 days). */
    f.in.recent_days = 0;
    text = build(&f.in);
    T_NOT_CONTAINS(text, fmt("%s: no orders.", D(60)));
    T_LINE(text, fmt("%s: no orders. Your note: waiting for a pullback", D(61)));
    free(text);

    /* Orders unavailable: the outcome is unknown, not "not accepted". */
    f.in.recent_days = 6;
    f.in.orders_json = NULL;
    text = build(&f.in);
    T_NOT_CONTAINS(text, "not accepted by the broker");
    T_LINE(text, fmt("%s: BUY 2330 TWSE x 1,000 shares -- outcome unknown (your order list could not be loaded "
                     "today). Your reason: strong momentum",
                     D(62)));
    free(text);

    /* FILLED order without its trade record. */
    f.in.orders_json = f.orders;
    f.in.trades_json = "[]";
    text = build(&f.in);
    T_LINE(text, fmt("%s: BUY 2330 TWSE x 1,000 shares -- filled. Your reason: strong momentum", D(62)));
    free(text);

    /* No state database / no history wording. */
    f.in.trades_json = f.trades;
    f.in.state_db = NULL;
    text = build(&f.in);
    T_LINE(text, "No earlier decisions are on record.");
    free(text);
    fixture_free(&f);
}

static void test_first_and_last_day(void) {
    fixture_t f;
    fixture_init(&f);
    f.in.day_index = 0;
    f.in.portfolio_json = "[]";
    char *text = build(&f.in);
    assert_no_leak(text, 0);
    T_CONTAINS(text, "It is trading day 1 of 80");
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    T_LINE(text, "  TAIEX (TWSE weighted index): 18,000.00 | 1d n/a | 5d n/a | 20d n/a | 60d n/a");
    T_LINE(text, "United States: no session had closed yet within the available history.");
    T_LINE(text, "2330 | TWSE | 台積電 | 900.00 | n/a | n/a | n/a | n/a | 905.00 | 895.00 | n/a");
    free(text);

    f.in.day_index = N_DAYS - 1;
    text = build(&f.in);
    T_LINE(text, "This is the last day of the period. Orders submitted now will not be executed.");
    free(text);
    fixture_free(&f);
}

/* ---- 7. snapshot_value_account ---------------------------------------------------- */

static void test_value_account(void) {
    fixture_t f;
    fixture_init(&f);
    int64_t cash = -1, value = -1, unreal = -1, realized = -1;
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], ACCOUNT_JSON, PORTFOLIO_JSON, &cash, &value, &unreal,
                                    &realized, NULL) == 0);
    T_ASSERT_EQ_I64(cash, 70000005000LL);
    T_ASSERT_EQ_I64(value, NTD(2156010));   /* same as "Stock holdings at today's close" */
    T_ASSERT_EQ_I64(unreal, -NTD(183978));  /* same as the text */
    T_ASSERT_EQ_I64(realized, -123455000LL);

    /* Earlier as_of: 2330 at 900.00, 6666 at 55.505, 1101 at 40.00. */
    T_ASSERT(snapshot_value_account(f.market, g_cal[63], ACCOUNT_JSON, PORTFOLIO_JSON, NULL, &value, &unreal,
                                    NULL, NULL) == 0);
    T_ASSERT_EQ_I64(value, NTD(1800000 + 111010 + 40000));
    T_ASSERT_EQ_I64(unreal, NTD(-400000 + 11022 + 0));

    /* Later as_of uses the later bars (here the sentinel 7,777.77). */
    T_ASSERT(snapshot_value_account(f.market, g_cal[70], ACCOUNT_JSON, PORTFOLIO_JSON, NULL, &value, NULL, NULL, NULL) ==
             0);
    T_ASSERT_EQ_I64(value, STOCK_AFTER_T * 5000);

    /* Before the first bar: valued at average cost (flat). */
    T_ASSERT(snapshot_value_account(f.market, 20200101, ACCOUNT_JSON, PORTFOLIO_JSON, NULL, &value, &unreal, NULL, NULL) ==
             0);
    T_ASSERT_EQ_I64(value, NTD(2200000) + 2000 * 499940 + NTD(40000));
    T_ASSERT_EQ_I64(unreal, 0);

    /* Empty portfolio is valid. */
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], ACCOUNT_JSON, "[]", &cash, &value, &unreal, NULL, NULL) == 0);
    T_ASSERT_EQ_I64(value, 0);
    T_ASSERT_EQ_I64(unreal, 0);

    /* Unusable inputs are errors, not a silent zero. */
    T_ASSERT(snapshot_value_account(NULL, g_cal[T_IDX], ACCOUNT_JSON, PORTFOLIO_JSON, NULL, NULL, NULL, NULL, NULL) != 0);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], NULL, PORTFOLIO_JSON, NULL, NULL, NULL, NULL, NULL) != 0);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], "{oops", PORTFOLIO_JSON, NULL, NULL, NULL, NULL, NULL) != 0);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], "{\"cash_balance_scaled\":\"1\"}", PORTFOLIO_JSON, NULL,
                                    NULL, NULL, NULL, NULL) != 0);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], ACCOUNT_JSON, NULL, NULL, NULL, NULL, NULL, NULL) != 0);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], ACCOUNT_JSON, "{\"x\":1}", NULL, NULL, NULL, NULL, NULL) != 0);
    fixture_free(&f);
}

/* ---- 8. robustness -------------------------------------------------------------- */

static void test_invalid_inputs(void) {
    fixture_t f;
    fixture_init(&f);
    T_ASSERT(snapshot_build_text(NULL) == NULL);
    snapshot_inputs_t in = f.in;
    in.market_db = NULL;
    T_ASSERT(snapshot_build_text(&in) == NULL);
    in = f.in;
    in.calendar = NULL;
    T_ASSERT(snapshot_build_text(&in) == NULL);
    in = f.in;
    in.calendar_len = 0;
    T_ASSERT(snapshot_build_text(&in) == NULL);
    in = f.in;
    in.day_index = -1;
    T_ASSERT(snapshot_build_text(&in) == NULL);
    in = f.in;
    in.day_index = N_DAYS;
    T_ASSERT(snapshot_build_text(&in) == NULL);
    fixture_free(&f);
}

static void test_malformed_bodies(void) {
    fixture_t f;
    fixture_init(&f);
    static const char *BAD[] = {"", "{", "[", "null", "42", "\"str\"", "{\"a\":1}", "[1,2,3]", "[null,{}]",
                                "[{\"ticker\":5,\"market\":null,\"shares\":\"x\"}]"};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        f.in.account_json = BAD[i];
        f.in.portfolio_json = BAD[i];
        f.in.orders_json = BAD[i];
        f.in.trades_json = BAD[i];
        char *text = build(&f.in);
        assert_no_leak(text, T_IDX);
        T_LINE(text, "Account data is unavailable today.");
        T_CONTAINS(text, "## Your recent decisions");
        free(text);
    }

    /* All bodies NULL and no state DB. */
    f.in.account_json = f.in.portfolio_json = f.in.orders_json = f.in.trades_json = NULL;
    f.in.state_db = NULL;
    char *text = build(&f.in);
    T_LINE(text, "Account data is unavailable today.");
    T_LINE(text, "No earlier decisions are on record.");
    free(text);

    /* Account fine but the portfolio failed to load: do not claim "no
     * holdings" and do not show a total that leaves holdings out. */
    f.in.account_json = ACCOUNT_JSON;
    f.in.portfolio_json = NULL;
    text = build(&f.in);
    T_NOT_CONTAINS(text, "Holdings: none");
    T_NOT_CONTAINS(text, "Total account value");
    T_LINE(text, "Account data is unavailable today.");
    free(text);

    /* Positions with bad fields are skipped, valid ones kept. */
    f.in.portfolio_json =
        "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":-1000,\"average_cost_scaled\":1},"
        "{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":\"1000\"},"
        "{\"market\":\"TWSE\",\"shares\":1000},"
        "{\"ticker\":\"1101\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":400000}]";
    text = build(&f.in);
    T_CONTAINS(text, "  1101 TWSE 台泥: 1,000 shares");
    T_NOT_CONTAINS(text, "  2330 TWSE");
    T_NOT_CONTAINS(text, "   TWSE ");
    free(text);

    /* A state DB without any of the tables. */
    sqlite3 *empty_state = NULL;
    T_ASSERT(sqlite3_open(":memory:", &empty_state) == SQLITE_OK);
    f.in.state_db = empty_state;
    f.in.portfolio_json = PORTFOLIO_JSON;
    text = build(&f.in);
    T_LINE(text, "No earlier decisions are on record.");
    free(text);
    /* state_db set but ids missing. */
    f.in.state_db = f.state;
    f.in.experiment_id = NULL;
    text = build(&f.in);
    T_LINE(text, "No earlier decisions are on record.");
    free(text);
    sqlite3_close(empty_state);
    fixture_free(&f);
}

static void test_missing_tables(void) {
    /* Market DB without a securities table: names are blank. */
    sqlite3 *db = market_db_create(false);
    snapshot_inputs_t in;
    memset(&in, 0, sizeof(in));
    in.market_db = db;
    in.calendar = g_cal;
    in.calendar_len = N_DAYS;
    in.day_index = T_IDX;
    in.account_json = ACCOUNT_JSON;
    in.portfolio_json = PORTFOLIO_JSON;
    char *text = build(&in);
    assert_no_leak(text, T_IDX);
    T_CONTAINS(text, "2330 | TWSE |  | 1,000.00 | +25.00%");
    T_CONTAINS(text, "  2330 TWSE : 2,000 shares");
    free(text);
    sqlite3_close(db);

    /* A database with no tables at all. */
    T_ASSERT(sqlite3_open(":memory:", &db) == SQLITE_OK);
    in.market_db = db;
    text = build(&in);
    T_LINE(text, "  TAIEX (TWSE weighted index): not available");
    T_LINE(text, "  TPEx index (OTC market): not available");
    T_LINE(text, "United States: no session had closed yet within the available history.");
    T_CONTAINS(text, "The 0 most actively traded");
    T_LINE(text, "2330 | TWSE |  | no price history yet");
    /* No bar at all: valued at average cost, and said so. */
    T_LINE(text, "Stock holdings at today's close: NT$2,339,988");
    T_LINE(text, "  2330 TWSE : 2,000 shares | average cost 1,100.00 | no closing price yet, valued at average "
                 "cost | unrealized +NT$0 (+0.00%)");
    free(text);
    in.portfolio_json = "[]";
    text = build(&in);
    T_LINE(text, "(no stock traded today)");
    free(text);
    sqlite3_close(db);
}

/* ---- point-in-time on the bank bodies -------------------------------------------- */

static void test_bank_records_after_today_ignored(void) {
    fixture_t f;
    fixture_init(&f);
    free(f.trades);
    f.trades = trades_json_create(true);
    f.in.trades_json = f.trades;
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_CONTAINS(text, fmt("  2330 TWSE 台積電: 2,000 shares | average cost 1,100.00 | today's close 1,000.00 | "
                         "unrealized -NT$200,000 (-9.09%%) | held since %s (26 trading days)",
                         D(40)));
    free(text);

    /* Viewed from T' = d63: the d62 BUY that executed on d63 (= T') is
     * shown as filled; the d63 decisions are T''s own and not shown. */
    f.in.day_index = 63;
    f.in.portfolio_json = "[]";
    text = build(&f.in);
    T_LINE(text, fmt("%s: BUY 2330 TWSE x 1,000 shares -- filled on %s at 1,050.00 (fees and tax NT$1,496). "
                     "Your reason: strong momentum",
                     D(62), D(63)));
    T_NOT_CONTAINS(text, "take profit");
    T_NOT_CONTAINS(text, "diversify");
    free(text);
    fixture_free(&f);
}

/* ---- 9. formatting -------------------------------------------------------------- */

static void test_number_formatting(void) {
    fixture_t f;
    fixture_init(&f);
    f.in.account_json = "{\"cash_balance_scaled\":12345678904999,\"available_cash_scaled\":-15000,"
                        "\"realized_pnl_scaled\":5000}";
    f.in.portfolio_json =
        "[{\"ticker\":\"1101\",\"market\":\"TWSE\",\"shares\":1234000,\"average_cost_scaled\":-15000},"
        "{\"ticker\":\"2317\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":-5000},"
        "{\"ticker\":\"2603\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":2000049}]";
    f.in.initial_cash_scaled = 0;
    char *text = build(&f.in);
    T_LINE(text, "Cash: NT$1,234,567,890");                 /* .4999 rounds down */
    T_LINE(text, "Cash available for new orders: -NT$2");    /* -1.5 rounds away from zero */
    T_CONTAINS(text, "Realized P&L so far: +NT$1 |");        /* 0.5 rounds up */
    T_CONTAINS(text, "  1101 TWSE 台泥: 1,234,000 shares | average cost -1.50 | today's close 45.00 | "
                     "unrealized +NT$57,381,000 (n/a)");
    T_CONTAINS(text, "  2317 TWSE 鴻海: 1,000 shares | average cost -0.50 |");
    T_CONTAINS(text, "  2603 TWSE 長榮: 1,000 shares | average cost 200.00 | today's close 200.00 | "
                     "unrealized -NT$5 (-0.00%)");
    free(text);
    fixture_free(&f);
}

/* Chinese names are 3 bytes per character in UTF-8: a name longer than the
 * name buffer must be cut at a character boundary. */
static void test_long_utf8_name(void) {
    fixture_t f;
    fixture_init(&f);
    char longname[256] = "";
    for (int i = 0; i < 60; i++) strcat(longname, "長");
    exec_ok(f.market, fmt("UPDATE securities SET name = '%s' WHERE ticker = '2317';", longname));
    char *text = build(&f.in);
    T_ASSERT(utf8_valid(text));
    T_CONTAINS(text, "2317 | TWSE | 長長長");
    T_CONTAINS(text, "長 | 100.00 | +0.00%");
    free(text);
    fixture_free(&f);
}

/* Absurd values must not overflow (run under -fsanitize=undefined to see
 * it): shares * price, sums, total, and formatting of INT64_MIN. */
static void test_overflow_inputs(void) {
    fixture_t f;
    fixture_init(&f);
    f.in.account_json = "{\"cash_balance_scaled\":9223372036854774784,\"available_cash_scaled\":-9223372036854775808,"
                        "\"realized_pnl_scaled\":-9223372036854775808}";
    /* 2330: 9.22e18 market value (fits); 2317: pushes the holdings sum
     * past INT64_MAX; 2603: market value minus a negative cost overflows;
     * 4444: 1e300 is not an int64; 6666: shares x price overflows; 1101:
     * INT64_MIN average cost. Cash + holdings also overflows. */
    f.in.portfolio_json =
        "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":922000000000,\"average_cost_scaled\":1},"
        "{\"ticker\":\"2317\",\"market\":\"TWSE\",\"shares\":922000000000,\"average_cost_scaled\":1},"
        "{\"ticker\":\"2603\",\"market\":\"TWSE\",\"shares\":4600000000000,\"average_cost_scaled\":-2000000},"
        "{\"ticker\":\"4444\",\"market\":\"TWSE\",\"shares\":1e300,\"average_cost_scaled\":1e300},"
        "{\"ticker\":\"6666\",\"market\":\"TWSE\",\"shares\":9e15,\"average_cost_scaled\":9e15},"
        "{\"ticker\":\"1101\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":-9223372036854775808}]";
    f.in.initial_cash_scaled = 1;
    char *text = build(&f.in);
    T_CONTAINS(text, "## Your account");
    T_CONTAINS(text, "Cash available for new orders: -NT$922,337,203,685,478");
    T_CONTAINS(text, "Realized P&L so far: -NT$922,337,203,685,478");
    T_CONTAINS(text, "average cost -922,337,203,685,477.58");
    free(text);
    int64_t cash = 0, value = 0, unreal = 0;
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], f.in.account_json, f.in.portfolio_json, &cash, &value,
                                    &unreal, NULL, NULL) == 0);
    T_ASSERT(value > 0);
    fixture_free(&f);
}

/* ---- 10. stock table shape ------------------------------------------------------ */

static int count_fields(const char *line, size_t len) {
    int n = 1;
    for (size_t i = 0; i + 3 <= len; i++) {
        if (memcmp(line + i, " | ", 3) == 0) n++;
    }
    return n;
}

/* Corporate-action notes at the end of a stock row ("| ex-dividend today,
 * ..."), each one extra field. */
static int count_ca_notes(const char *line, size_t len) {
    static const char *NOTES[] = {" | ex-dividend ", " | ex-rights today", " | capital change effective today",
                                  " | share conversion ", " | corporate action effective today"};
    int n = 0;
    for (size_t k = 0; k < sizeof(NOTES) / sizeof(NOTES[0]); k++) {
        size_t nl = strlen(NOTES[k]);
        for (size_t i = 0; i + nl <= len; i++) {
            if (memcmp(line + i, NOTES[k], nl) == 0) n++;
        }
    }
    return n;
}

/* Every stock row has as many " | "-separated fields as the header. The
 * only exceptions: a trailing "did not trade today" note (one extra field
 * after the last column), corporate-action notes (one extra field each)
 * and a "no price history yet" row (4 fields, plus its notes). */
static void assert_stock_table_shape(const char *text) {
    const char *HEADER = "ticker | market | name | close | 1d | 5d | 20d | 60d | 20d high | 20d low | "
                         "volume vs 20d average\n";
    const char *p = strstr(text, HEADER);
    if (p == NULL) dump_and_fail(__FILE__, __LINE__, "no stock table header", HEADER, text);
    int header_fields = count_fields(p, strlen(HEADER) - 1);
    T_ASSERT(header_fields == 11);
    p += strlen(HEADER);
    int rows = 0;
    while (*p != '\0' && *p != '\n') {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        int fields = count_fields(p, len);
        const char *note = strstr(p, " | did not trade today, last close is from ");
        bool has_note = note != NULL && (eol == NULL || note < eol);
        const char *nohist = strstr(p, " | no price history yet");
        bool no_history = nohist != NULL && (eol == NULL || nohist < eol);
        int ca = count_ca_notes(p, len);
        if (!(fields == header_fields + (has_note ? 1 : 0) + ca || (no_history && fields == 4 + ca))) {
            char row[512];
            snprintf(row, sizeof(row), "%.*s", (int)len, p);
            dump_and_fail(__FILE__, __LINE__, "row does not match the header", row, text);
        }
        rows++;
        if (eol == NULL) break;
        p = eol + 1;
    }
    T_ASSERT(rows > 0);
}

static void test_stock_table_no_lot_column(void) {
    fixture_t f;
    fixture_init(&f);
    char *text = build(&f.in);
    T_NOT_CONTAINS(text, "cost of 1 lot");
    T_NOT_CONTAINS(text, "lot");
    T_LINE(text, "Returns are over the last 1, 5, 20 and 60 trading days. You can trade any whole number of shares.");
    assert_stock_table_shape(text);
    free(text);

    /* Same with a held stock that has no bar at all, and on day 1. */
    f.in.portfolio_json = "[{\"ticker\":\"7777\",\"market\":\"TWSE\",\"shares\":1000,\"average_cost_scaled\":100000}]";
    text = build(&f.in);
    assert_stock_table_shape(text);
    free(text);
    f.in.day_index = 0;
    f.in.portfolio_json = "[]";
    text = build(&f.in);
    assert_stock_table_shape(text);
    free(text);
    fixture_free(&f);
}

/* ---- 11. warm-up period ----------------------------------------------------------- */

static void set_meta(sqlite3 *db, const char *key, const char *value) {
    exec_ok(db, fmt("INSERT OR REPLACE INTO market_sqlite_meta (key, value) VALUES ('%s', '%s');", key, value));
}

/* A database whose investment period starts at idx `first`: everything
 * before it is warm-up history. The first backtest index is found the way
 * backtest_runner finds it. The first day has no holdings and no bank
 * records yet; the state DB still holds the fixture's decision rows dated
 * before `first`, which must never be shown. */
static void warmup_fixture_init(fixture_t *f, int first) {
    fixture_init(f);
    set_meta(f->market, "start", D(first));
    set_meta(f->market, "warmup_start", D(0));
    int64_t start = 0;
    int idx = snapshot_first_backtest_index(f->market, g_cal, N_DAYS, &start);
    T_ASSERT(idx == first);
    T_ASSERT_EQ_I64(start, g_cal[first]);
    f->in.first_backtest_index = idx;
}

static void test_warmup_first_backtest_day(void) {
    fixture_t f;
    warmup_fixture_init(&f, T_IDX);
    f.in.portfolio_json = "[]";
    f.in.orders_json = "[]";
    f.in.trades_json = "[]";
    f.in.account_json = "{\"cash_balance_scaled\":100000000000,\"available_cash_scaled\":100000000000,"
                        "\"realized_pnl_scaled\":0}";
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);

    /* The investment period is idx 66..79: 14 days, counted from idx 66. */
    T_LINE(text, fmt("Today is %s, after the market close. It is trading day 1 of 14 in your investment period "
                     "(%s to %s).",
                     D(T_IDX), D(T_IDX), D(N_DAYS - 1)));
    /* History starts with the warm-up, and 66 earlier days are enough for
     * every column: no n/a remark. */
    T_LINE(text, fmt("Price history starts on %s. Prices are not adjusted for dividends or splits. No news is "
                     "provided.",
                     D(0)));

    /* Returns on the first backtest day come from warm-up bars only. */
    T_LINE(text, "2330 | TWSE | 台積電 | 1,000.00 | +25.00% | -20.00% | +100.00% | +150.00% | 1,255.00 | "
                 "795.00 | 2.00x");
    T_LINE(text, "2317 | TWSE | 鴻海 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.29x");
    T_LINE(text, "  TAIEX (TWSE weighted index): 20,000.00 | 1d +5.26% | 5d +25.00% | 20d -20.00% | 60d +100.00%");
    T_LINE(text, "  S&P 500: 6,000.00 | 1d +20.00% | 5d +20.00% | 20d +20.00% | 60d +20.00%");

    /* Universe ranked by turnover over idx 47..66, all but today in the
     * warm-up (same order as test_universe_selection). */
    T_CONTAINS(text, "The 7 most actively traded Taiwanese common stocks (by average daily turnover over the "
                     "last 20 trading days). This is the set of stocks you receive data for.");
    T_ORDER(text, "2330 | ", "2317 | ");
    T_ORDER(text, "2317 | ", "2603 | ");
    T_ORDER(text, "2603 | ", "3333 | ");
    T_ORDER(text, "3333 | ", "5555 | ");
    T_ORDER(text, "5555 | ", "4444 | ");
    T_ORDER(text, "4444 | ", "9999 | ");

    /* No decision exists before the first backtest day, even though the
     * state DB has rows dated in the warm-up. */
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    T_NOT_CONTAINS(text, "waiting for a pullback");
    T_NOT_CONTAINS(text, "strong momentum");
    T_NOT_CONTAINS(text, "Your reason");
    T_LINE(text, "Holdings: none. The whole account is in cash.");
    assert_stock_table_shape(text);
    free(text);

    /* recent_days larger than the whole warm-up changes nothing. */
    f.in.recent_days = 1000;
    text = build(&f.in);
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    T_NOT_CONTAINS(text, "no orders.");
    free(text);

    /* Without a state DB the first day says the same. */
    f.in.state_db = NULL;
    text = build(&f.in);
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    free(text);
    fixture_free(&f);
}

/* A stock that traded only in the warm-up (huge turnover inside the
 * 20-day window, but no bar on T) is history, not a tradable stock. */
static void test_warmup_only_stock_not_in_universe(void) {
    fixture_t f;
    warmup_fixture_init(&f, T_IDX);
    exec_ok(f.market, "BEGIN;");
    for (int i = 0; i < T_IDX; i++) add_flat(f.market, "8888", "TWSE", i, PX(50000), 1000000000);
    exec_ok(f.market, "COMMIT;");
    add_name(f.market, "8888", "TWSE", "暖身股", 0, 99999999);
    f.in.portfolio_json = "[]";
    f.in.universe_size = SNAPSHOT_MAX_UNIVERSE_SIZE;
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_NO_LINE_PREFIX(text, "8888 | ");
    T_NOT_CONTAINS(text, "暖身股");
    T_CONTAINS(text, "The 7 most actively traded");
    free(text);

    /* Also when the warm-up stock stops long before the first day. */
    exec_ok(f.market, fmt("DELETE FROM market_daily_bars WHERE ticker = '8888' AND trade_date > %lld;",
                          (long long)g_cal[40]));
    text = build(&f.in);
    T_NO_LINE_PREFIX(text, "8888 | ");
    free(text);
    fixture_free(&f);
}

static void test_warmup_held_since_and_recent(void) {
    fixture_t f;
    warmup_fixture_init(&f, 63);
    /* Bought on the first backtest day (idx 63). */
    buf_t trades = {NULL, 0, 0};
    buf_add(&trades, "[");
    add_trade(&trades, 30, 63, "2330", "TWSE", false, 2000, PX(110000), NTD(3135), 0, 0);
    buf_add(&trades, "]");
    f.in.trades_json = trades.data;
    f.in.portfolio_json = "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":11000000}]";
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_CONTAINS(text, fmt("Today is %s, after the market close. It is trading day 4 of 17 in your investment "
                         "period (%s to %s).",
                         D(T_IDX), D(63), D(N_DAYS - 1)));
    T_CONTAINS(text, fmt("unrealized -NT$200,000 (-9.09%%) | held since %s (3 trading days)", D(63)));

    /* Decisions from idx 63 on only, although recent_days = 6 would reach
     * back to idx 60 and the state DB has rows there. */
    /* (This trades list has no record for the 2317 sale: "filled" only.) */
    T_LINE(text, fmt("%s: SELL 2317 TWSE x 1,000 shares -- filled. Your reason: take profit", D(63)));
    T_LINE(text, fmt("%s: BUY 2603 TWSE x 2,000 shares -- waiting to be executed. Your reason: retry", D(65)));
    T_ORDER(text, fmt("%s: SELL 2317", D(63)), fmt("%s: BUY 2603 TWSE x 2,000", D(65)));
    T_NOT_CONTAINS(text, "strong momentum");        /* idx 62 */
    T_NOT_CONTAINS(text, "waiting for a pullback"); /* idx 61 */
    T_NOT_CONTAINS(text, fmt("%s: no orders.", D(60)));
    T_NOT_CONTAINS(text, "first decision day");
    free(text);

    /* On the first backtest day itself: held for 0 days. */
    f.in.day_index = 63;
    text = build(&f.in);
    T_CONTAINS(text, "It is trading day 1 of 17");
    T_CONTAINS(text, fmt("held since %s (0 trading days)", D(63)));
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    free(text);
    free(trades.data);
    fixture_free(&f);
}

static void test_na_remark(void) {
    fixture_t f;
    fixture_init(&f);
    const char *with_remark = "Price history starts on %s, so some longer returns show n/a. Prices are not adjusted "
                              "for dividends or splits. No news is provided.";
    const char *without_remark = "Price history starts on %s. Prices are not adjusted for dividends or splits. No "
                                 "news is provided.";
    f.in.portfolio_json = "[]";

    /* 59 earlier days: 2330's 60-day return is n/a, and the remark is there. */
    f.in.day_index = 59;
    char *text = build(&f.in);
    T_LINE(text, fmt(with_remark, D(0)));
    T_LINE(text, "2330 | TWSE | 台積電 | 900.00 | +0.00% | +0.00% | +0.00% | n/a | 905.00 | 495.00 | 0.29x");
    free(text);

    /* 60 earlier days: the 60-day return exists and the remark is gone. */
    f.in.day_index = 60;
    text = build(&f.in);
    T_LINE(text, fmt(without_remark, D(0)));
    T_NOT_CONTAINS(text, "longer returns show n/a");
    T_LINE(text, "2330 | TWSE | 台積電 | 900.00 | +0.00% | +0.00% | +0.00% | +0.00% | 905.00 | 495.00 | 0.29x");
    free(text);

    /* A short warm-up (10 days) still needs the remark on day 1. */
    fixture_free(&f);
    warmup_fixture_init(&f, 10);
    f.in.day_index = 10;
    f.in.portfolio_json = "[]";
    text = build(&f.in);
    T_CONTAINS(text, fmt("It is trading day 1 of 70 in your investment period (%s to %s).", D(10), D(N_DAYS - 1)));
    T_LINE(text, fmt(with_remark, D(0)));
    free(text);
    /* ... and drops it once 60 days of history precede today. */
    f.in.day_index = 60;
    text = build(&f.in);
    T_CONTAINS(text, "It is trading day 51 of 70");
    T_LINE(text, fmt(without_remark, D(0)));
    free(text);
    fixture_free(&f);
}

/* The full text for an old-style database (no warm-up rows, no meta keys,
 * inputs at their defaults). Identical to the text before the warm-up
 * change except for the removed lot-cost column, the sentence above the
 * table, and the n/a remark, which is dropped because 66 days of history
 * precede T. */
static const char *OLD_STYLE_GOLDEN =
    "Today is 2026-04-07, after the market close. It is trading day 67 of 80 in your investment period "
    "(2026-01-05 to 2026-04-24).\n"
    "Orders you submit now are executed on 2026-04-08 at that day's VWAP.\n"
    "Price history starts on 2026-01-05. Prices are not adjusted for dividends or splits. No news is provided.\n"
    "\n"
    "## Market indices\n"
    "\n"
    "Taiwan, at today's close:\n"
    "  TAIEX (TWSE weighted index): 20,000.00 | 1d +5.26% | 5d +25.00% | 20d -20.00% | 60d +100.00%\n"
    "  TPEx index (OTC market): 500.00 | 1d +0.00% | 5d +0.00% | 20d n/a | 60d n/a\n"
    "\n"
    "United States, latest session that had closed before today's Taiwan session (2026-04-06):\n"
    "  S&P 500: 6,000.00 | 1d +20.00% | 5d +20.00% | 20d +20.00% | 60d +20.00%\n"
    "\n"
    "## Stocks\n"
    "\n"
    "The 7 most actively traded Taiwanese common stocks (by average daily turnover over the last 20 trading "
    "days), followed by your holdings that are not among them. This is the set of stocks you receive data for.\n"
    "Returns are over the last 1, 5, 20 and 60 trading days. You can trade any whole number of shares.\n"
    "\n"
    "ticker | market | name | close | 1d | 5d | 20d | 60d | 20d high | 20d low | volume vs 20d average\n"
    "2330 | TWSE | 台積電 | 1,000.00 | +25.00% | -20.00% | +100.00% | +150.00% | 1,255.00 | 795.00 | 2.00x\n"
    "2317 | TWSE | 鴻海 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.29x\n"
    "2603 | TWSE | 長榮 | 200.00 | +0.00% | +0.00% | +0.00% | n/a | 200.00 | 200.00 | 1.00x\n"
    "3333 | TWSE | 間歇股 | 150.00 | +0.00% | +0.00% | +0.00% | n/a | 150.00 | 150.00 | 2.00x\n"
    "5555 | TPEX | 新股 | 60.00 | +25.00% | +20.00% | n/a | n/a | 60.00 | 48.00 | 2.00x\n"
    "4444 | TWSE | 舊熱門 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.00x\n"
    "9999 | TWSE | 未來股 | 10.00 | +0.00% | +0.00% | +0.00% | +0.00% | 10.00 | 10.00 | 1.00x\n"
    "6666 | TWSE | 冷門股 | 55.51 | +0.00% | +0.00% | +0.00% | +0.00% | 55.51 | 55.51 | 1.00x | did not trade "
    "today, last close is from 2026-04-02\n"
    "1101 | TWSE | 台泥 | 45.00 | +12.50% | +12.50% | +12.50% | +12.50% | 45.00 | 40.00 | 1.00x\n"
    "\n"
    "## Your account\n"
    "\n"
    "Cash: NT$7,000,001\n"
    "Cash available for new orders: NT$6,500,000\n"
    "Stock holdings at today's close: NT$2,156,010\n"
    "Total account value: NT$9,156,011 (-8.44% since the start; starting capital NT$10,000,000)\n"
    "Realized P&L so far: -NT$12,346 | Unrealized P&L on current holdings: -NT$183,978\n"
    "\n"
    "Holdings:\n"
    "  2330 TWSE 台積電: 2,000 shares | average cost 1,100.00 | today's close 1,000.00 | unrealized -NT$200,000 "
    "(-9.09%) | held since 2026-03-02 (26 trading days)\n"
    "  6666 TWSE 冷門股: 2,000 shares | average cost 49.99 | last close 55.51 (from 2026-04-02, did not trade "
    "today) | unrealized +NT$11,022 (+11.02%) | held since 2026-02-16 (36 trading days)\n"
    "  1101 TWSE 台泥: 1,000 shares | average cost 40.00 | today's close 45.00 | unrealized +NT$5,000 (+12.50%) | "
    "held since 2026-04-06 (1 trading day)\n"
    "\n"
    "## Your recent decisions\n"
    "\n"
    "2026-03-30: no orders.\n"
    "2026-03-31: no orders. Your note: waiting for a pullback\n"
    "2026-04-01: BUY 2330 TWSE x 1,000 shares -- filled on 2026-04-02 at 1,050.00 (fees and tax NT$1,496). Your "
    "reason: strong momentum\n"
    "2026-04-02: SELL 2317 TWSE x 1,000 shares -- filled on 2026-04-03 at 101.00 (fees and tax NT$446), realized "
    "P&L +NT$1,000. Your reason: take profit\n"
    "2026-04-02: BUY 2603 TWSE x 1,000 shares -- rejected at execution: INSUFFICIENT_CASH. Your reason: "
    "diversify\n"
    "2026-04-03: BUY 5555 TPEX x 1,000 shares -- not filled (the stock did not trade or was not tradable on the "
    "execution day). Your reason: new listing\n"
    "2026-04-03: SELL 6666 TWSE x 1,000 shares -- not accepted by the broker (for example: not tradable that day, "
    "or a buy and sell of the same stock on the same day). Your reason: cut loss\n"
    "2026-04-03: BUY 1101 TWSE x 1,000 shares -- filled on 2026-04-06 at 40.00 (fees and tax NT$57). Your reason: "
    "cheap\n"
    "2026-04-06: BUY 2603 TWSE x 2,000 shares -- waiting to be executed. Your reason: retry";

static void test_old_style_database_unchanged(void) {
    fixture_t f;
    fixture_init(&f); /* memset: first_backtest_index = 0 */
    T_ASSERT(f.in.first_backtest_index == 0);
    T_ASSERT(g_cal[0] == 20260105 && g_cal[T_IDX] == 20260407); /* the golden's dates */
    char *text = build(&f.in);
    if (strcmp(text, OLD_STYLE_GOLDEN) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden", "", text);
    free(text);

    /* An old database: meta table without 'start', or without the table
     * at all, means index 0, and so does 'start' = the first calendar day. */
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, NULL) == 0);
    int64_t start = -1;
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, &start) == 0);
    T_ASSERT_EQ_I64(start, 0);
    set_meta(f.market, "start", D(0));
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, &start) == 0);
    T_ASSERT_EQ_I64(start, g_cal[0]);
    exec_ok(f.market, "DROP TABLE market_sqlite_meta;");
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, &start) == 0);
    T_ASSERT_EQ_I64(start, 0);
    /* A day 1 of an old database still says it is the first decision day. */
    f.in.day_index = 0;
    f.in.portfolio_json = "[]";
    text = build(&f.in);
    T_CONTAINS(text, fmt("It is trading day 1 of 80 in your investment period (%s to %s).", D(0), D(N_DAYS - 1)));
    T_LINE(text, "This is your first decision day. You have no earlier decisions.");
    free(text);
    fixture_free(&f);
}

static void test_first_backtest_index_lookup(void) {
    fixture_t f;
    fixture_init(&f);
    int64_t start = 0;
    /* A start on a non-trading day (Saturday after idx 4) maps to the next
     * trading day. */
    T_ASSERT(g_cal[4] == 20260109 && g_cal[5] == 20260112);
    set_meta(f.market, "start", "2026-01-10");
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, &start) == 5);
    T_ASSERT_EQ_I64(start, 20260110);
    set_meta(f.market, "start", D(T_IDX));
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, NULL) == T_IDX);
    set_meta(f.market, "start", "2025-01-01"); /* before the calendar: index 0 */
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, NULL) == 0);
    /* After the last calendar day, or not a date: an error, never a guess. */
    set_meta(f.market, "start", "2027-01-01");
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, NULL) == -1);
    static const char *BAD[] = {"", "20260110", "2026/01/10", "2026-1-10", "2026-01-10T00:00", "2026-13-01",
                                "2026-01-00", "abcd-ef-gh"};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        set_meta(f.market, "start", BAD[i]);
        T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, N_DAYS, &start) == -1);
    }
    T_ASSERT(snapshot_first_backtest_index(NULL, g_cal, N_DAYS, NULL) == -1);
    T_ASSERT(snapshot_first_backtest_index(f.market, NULL, N_DAYS, NULL) == -1);
    T_ASSERT(snapshot_first_backtest_index(f.market, g_cal, 0, NULL) == -1);
    fixture_free(&f);
}

/* The sentinel checks with a warm-up of any length: warm-up only adds
 * older data, so nothing dated after T may appear either. */
static void test_warmup_point_in_time(void) {
    static const int FIRSTS[] = {1, 30, 47, 61, 65, T_IDX};
    for (size_t k = 0; k < sizeof(FIRSTS) / sizeof(FIRSTS[0]); k++) {
        fixture_t f;
        warmup_fixture_init(&f, FIRSTS[k]);
        free(f.trades);
        f.trades = trades_json_create(true); /* bank records dated after T */
        f.in.trades_json = f.trades;
        char *text = build(&f.in);
        assert_no_leak(text, T_IDX);
        T_CONTAINS(text, fmt("It is trading day %d of %d in your investment period (%s to %s).",
                             T_IDX - FIRSTS[k] + 1, N_DAYS - FIRSTS[k], D(FIRSTS[k]), D(N_DAYS - 1)));
        /* Same returns as without warm-up: the bars are the same. */
        T_LINE(text, "2330 | TWSE | 台積電 | 1,000.00 | +25.00% | -20.00% | +100.00% | +150.00% | 1,255.00 | "
                     "795.00 | 2.00x");
        /* No recent decision earlier than the first backtest day. */
        for (int i = 0; i < FIRSTS[k]; i++) T_NO_LINE_PREFIX(text, fmt("%s: ", D(i)));
        free(text);
        fixture_free(&f);
    }

    /* first_backtest_index outside [0, day_index] is rejected. */
    fixture_t f;
    fixture_init(&f);
    f.in.first_backtest_index = -1;
    T_ASSERT(snapshot_build_text(&f.in) == NULL);
    f.in.first_backtest_index = T_IDX + 1;
    T_ASSERT(snapshot_build_text(&f.in) == NULL);
    f.in.first_backtest_index = T_IDX;
    char *text = build(&f.in);
    free(text);
    fixture_free(&f);
}

/* ---- 12. corporate actions ---------------------------------------------------------- */

/* Same statement as python/etl/load_corporate_actions.py CREATE_TABLE_SQL. */
static const char *CORPORATE_ACTIONS_SCHEMA_SQL =
    "CREATE TABLE corporate_actions ("
    "    event_id                     TEXT PRIMARY KEY,"
    "    market                       TEXT NOT NULL,"
    "    ticker                       TEXT NOT NULL,"
    "    ex_date                      INTEGER NOT NULL,"
    "    action_type                  TEXT NOT NULL,"
    "    cash_dividend_e12            INTEGER,"
    "    stock_dividend_ratio_e12     INTEGER,"
    "    share_exchange_ratio_e12     INTEGER,"
    "    cash_return_per_share_e12    INTEGER,"
    "    indicative_cash_dividend_e12 INTEGER,"
    "    cash_amount_announced_at     TEXT,"
    "    cash_amount_announced_date   INTEGER,"
    "    payment_date                 INTEGER,"
    "    share_delivery_date          INTEGER,"
    "    share_tradable_date          INTEGER,"
    "    target_market                TEXT,"
    "    target_ticker                TEXT,"
    "    announced_date               INTEGER,"
    "    currency                     TEXT,"
    "    quality_status               TEXT"
    ");";

#define NOV INT64_MIN /* "NULL" for add_ca() */
#define E12(units, millionths) ((int64_t)(units) * 1000000000000LL + (int64_t)(millionths) * 1000000LL)

typedef struct {
    const char *event_id, *ticker, *market, *type;
    int64_t ex_date, cash, stock, exchange, cash_return, indicative, announced, payment;
    const char *target_ticker;
} ca_spec_t;

static void bind_nullable(sqlite3_stmt *st, int idx, int64_t v) {
    if (v == NOV) {
        sqlite3_bind_null(st, idx);
    } else {
        sqlite3_bind_int64(st, idx, v);
    }
}

/* One market.sqlite corporate_actions row. Columns left 0 in the spec are
 * NULL unless stated with a value; NOV is NULL as well. */
static void add_ca(sqlite3 *db, ca_spec_t s) {
    sqlite3_stmt *st = NULL;
    T_ASSERT(sqlite3_prepare_v2(db,
                                "INSERT INTO corporate_actions (event_id, market, ticker, ex_date, action_type, "
                                "cash_dividend_e12, stock_dividend_ratio_e12, share_exchange_ratio_e12, "
                                "cash_return_per_share_e12, indicative_cash_dividend_e12, cash_amount_announced_date, "
                                "payment_date, target_market, target_ticker, currency) "
                                "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,'NTD');",
                                -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, s.event_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, s.market ? s.market : "TWSE", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, s.ticker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, s.ex_date);
    sqlite3_bind_text(st, 5, s.type, -1, SQLITE_TRANSIENT);
    bind_nullable(st, 6, s.cash ? s.cash : NOV);
    bind_nullable(st, 7, s.stock ? s.stock : NOV);
    bind_nullable(st, 8, s.exchange ? s.exchange : NOV);
    bind_nullable(st, 9, s.cash_return ? s.cash_return : NOV);
    bind_nullable(st, 10, s.indicative ? s.indicative : NOV);
    bind_nullable(st, 11, s.announced ? s.announced : NOV);
    bind_nullable(st, 12, s.payment ? s.payment : NOV);
    if (s.target_ticker) {
        sqlite3_bind_text(st, 13, s.market ? s.market : "TWSE", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 14, s.target_ticker, -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(st, 13);
        sqlite3_bind_null(st, 14);
    }
    T_ASSERT(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}

/* One GET /corporate-actions/me row, in the shape src/bank_api.c
 * corporate_action_to_json() emits. Money in whole NT$. */
typedef struct {
    const char *event_id, *ticker, *type, *status, *new_ticker;
    int64_t ex_date, payment_date; /* payment_date 0 = null */
    int64_t shares_held, shares_after, new_shares, avg_before, avg_after;
    int64_t entitlement_ntd, credited_ntd;
    bool indicative, paid, needs_review;
} lrow_t;

static void add_lrow(buf_t *b, lrow_t r) {
    char pay[24], newt[32];
    if (r.payment_date > 0) {
        snprintf(pay, sizeof(pay), "%lld", (long long)r.payment_date);
    } else {
        snprintf(pay, sizeof(pay), "null");
    }
    if (r.new_ticker) {
        snprintf(newt, sizeof(newt), "\"%s\"", r.new_ticker);
    } else {
        snprintf(newt, sizeof(newt), "null");
    }
    const char *status = r.status ? r.status : "APPLIED";
    int64_t receivable = r.paid ? 0 : r.entitlement_ntd - r.credited_ntd;
    buf_add(b,
            "%s{\"event_id\":\"%s\",\"ticker\":\"%s\",\"market\":\"TWSE\",\"action_type\":\"%s\",\"ex_date\":%lld,"
            "\"shares_held\":%lld,\"cash_entitlement_scaled\":%lld,\"amount_is_indicative\":%s,\"payment_date\":%s,"
            "\"paid\":%s,\"cash_credited_scaled\":%lld,\"cash_receivable_scaled\":%lld,\"shares_after\":%lld,"
            "\"shares_change\":%lld,\"new_ticker\":%s,\"new_market\":%s,\"new_shares\":%lld,"
            "\"fractional_shares_dropped_e12\":0,\"average_cost_before_scaled\":%lld,"
            "\"average_cost_after_scaled\":%lld,\"status\":\"%s\",\"needs_review\":%s,\"note\":\"\"}",
            b->len > 1 ? "," : "", r.event_id, r.ticker, r.type, (long long)r.ex_date, (long long)r.shares_held,
            (long long)NTD(r.entitlement_ntd), r.indicative ? "true" : "false", pay, r.paid ? "true" : "false",
            (long long)NTD(r.credited_ntd), (long long)NTD(receivable), (long long)r.shares_after,
            (long long)(r.shares_after - r.shares_held), newt, r.new_ticker ? "\"TWSE\"" : "null",
            (long long)r.new_shares, (long long)r.avg_before, (long long)r.avg_after, status,
            (r.needs_review || strcmp(status, "APPLIED") != 0) ? "true" : "false");
}

/* Sets the ledger body from rows (replacing an earlier one). */
static void set_ledger(fixture_t *f, const lrow_t *rows, size_t n) {
    free(f->ledger);
    buf_t b = {NULL, 0, 0};
    buf_add(&b, "[");
    for (size_t i = 0; i < n; i++) add_lrow(&b, rows[i]);
    buf_add(&b, "]");
    f->ledger = b.data;
    f->in.corporate_actions_json = f->ledger;
}

/* The fixture's account body with a cash_receivable_scaled field. */
static void set_account_receivable(fixture_t *f, int64_t receivable_scaled) {
    free(f->account);
    buf_t b = {NULL, 0, 0};
    buf_add(&b,
            "{\"account_id\":\"agent_a\",\"cash_balance_scaled\":70000005000,\"available_cash_scaled\":65000000000,"
            "\"holdings_market_value_scaled\":4444444440000,\"total_equity_scaled\":4444444440000,"
            "\"realized_pnl_scaled\":-123455000,\"unrealized_pnl_scaled\":4444444440000,"
            "\"cash_receivable_scaled\":%lld}",
            (long long)receivable_scaled);
    f->account = b.data;
    f->in.account_json = f->account;
}

static void ca_fixture_init(fixture_t *f) {
    fixture_init(f);
    exec_ok(f->market, CORPORATE_ACTIONS_SCHEMA_SQL);
}

/* assert_no_leak(), except that calendar[allowed_idx] may appear: an
 * announced payment date after T is known on T. */
static void assert_no_leak_but_date(const char *text, int day_index, int allowed_idx) {
    static const char *SENTINELS[] = {
        "7,777.77", "7,777,770", "8,888.88", "9,999.99", "444,444,444", "FUTURE_SENTINEL", "TODAY_SENTINEL",
        "OLD_NOTE_SENTINEL", "台積電新名", "4.444444",
    };
    for (size_t i = 0; i < sizeof(SENTINELS) / sizeof(SENTINELS[0]); i++) T_NOT_CONTAINS(text, SENTINELS[i]);
    for (int i = day_index + 2; i < N_DAYS - 1; i++) {
        if (i != allowed_idx) T_NOT_CONTAINS(text, D(i));
    }
    T_ASSERT(utf8_valid(text));
}

/* OLD_STYLE_GOLDEN with one substring replaced (it must occur exactly once). */
static char *golden_with(const char *from, const char *to) {
    const char *at = strstr(OLD_STYLE_GOLDEN, from);
    T_ASSERT(at != NULL && strstr(at + 1, from) == NULL);
    buf_t b = {NULL, 0, 0};
    buf_add(&b, "%.*s%s%s", (int)(at - OLD_STYLE_GOLDEN), OLD_STYLE_GOLDEN, to, at + strlen(from));
    return b.data;
}

static const char *HOLDING_2330 = "  2330 TWSE 台積電: 2,000 shares | average cost 1,100.00 | today's close 1,000.00 | "
                                  "unrealized -NT$200,000 (-9.09%) | held since 2026-03-02 (26 trading days)";
static const char *ROW_2330 = "2330 | TWSE | 台積電 | 1,000.00 | +25.00% | -20.00% | +100.00% | +150.00% | 1,255.00 | "
                              "795.00 | 2.00x";
#define PAY_IDX 72 /* payment date used by most cases: after T, announced in advance */

/* A synthetic dividend (NT$5.000012 per share, more than two
 * decimals), with the given ex-date and payment date indices. */
static void add_2330_dividend(fixture_t *f, int ex_idx, int pay_idx) {
    add_ca(f->market, (ca_spec_t){.event_id = "ev2330", .ticker = "2330", .type = "cash_dividend",
                                  .ex_date = g_cal[ex_idx], .cash = E12(5, 12),
                                  .payment = pay_idx >= 0 ? g_cal[pay_idx] : 0});
}

static lrow_t lrow_2330_dividend(int ex_idx, int pay_idx, bool paid) {
    return (lrow_t){.event_id = "ev2330", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[ex_idx],
                    .payment_date = pay_idx >= 0 ? g_cal[pay_idx] : 0, .shares_held = 2000, .shares_after = 2000,
                    .avg_before = 11000000, .avg_after = 11000000,
                    .entitlement_ntd = 10000, /* floor(2,000 x 5.000012) */
                    .credited_ntd = paid ? 10000 : 0, .paid = paid, .needs_review = pay_idx < 0};
}

/* No events: byte-identical to the text before corporate actions. */
static void test_ca_no_events_unchanged(void) {
    fixture_t f;
    ca_fixture_init(&f);
    /* Events of other stocks and other days exist in the market table. */
    add_ca(f.market, (ca_spec_t){.event_id = "o1", .ticker = "2317", .type = "cash_dividend",
                                 .ex_date = g_cal[T_IDX - 1], .cash = E12(1, 0), .payment = g_cal[70]});
    add_ca(f.market, (ca_spec_t){.event_id = "o2", .ticker = "2330", .type = "cash_dividend",
                                 .ex_date = g_cal[T_IDX + 1], .cash = E12(4, 444444), .payment = g_cal[70]});
    add_ca(f.market, (ca_spec_t){.event_id = "o3", .ticker = "8888", .type = "cash_dividend",
                                 .ex_date = g_cal[T_IDX], .cash = E12(1, 0), .payment = g_cal[70]});
    static const char *BODIES[] = {NULL, "[]", "", "{", "null", "{\"a\":1}", "[1,null,{}]"};
    for (size_t i = 0; i < sizeof(BODIES) / sizeof(BODIES[0]); i++) {
        f.in.corporate_actions_json = BODIES[i];
        char *text = build(&f.in);
        if (strcmp(text, OLD_STYLE_GOLDEN) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden", "", text);
        free(text);
    }
    /* An account body with a zero receivable, too. */
    set_account_receivable(&f, 0);
    f.in.corporate_actions_json = "[]";
    char *text = build(&f.in);
    if (strcmp(text, OLD_STYLE_GOLDEN) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden", "", text);
    free(text);
    fixture_free(&f);

    /* A market database without the corporate_actions table at all. */
    fixture_init(&f);
    f.in.corporate_actions_json = "[]";
    text = build(&f.in);
    if (strcmp(text, OLD_STYLE_GOLDEN) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden", "", text);
    free(text);
    fixture_free(&f);
}

static void test_ca_ex_dividend_today(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_2330_dividend(&f, T_IDX, PAY_IDX);
    lrow_t rows[] = {lrow_2330_dividend(T_IDX, PAY_IDX, false)};
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, NTD(10000));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, PAY_IDX);

    /* Stock table: today's gap explained. */
    T_LINE(text, fmt("%s | ex-dividend today, NT$5.000012 per share", ROW_2330));
    assert_stock_table_shape(text);
    /* Account: the receivable is owed and part of the total (7,000,000.5 +
     * 2,156,010 + 10,000), and the return uses the same total. Unrealized
     * P&L is still close versus average cost. */
    T_LINE(text, "Stock holdings at today's close: NT$2,156,010");
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$10,000");
    T_LINE(text, "Total account value (cash, stock holdings and the amount owed to you): NT$9,166,011 (-8.34% since "
                 "the start; starting capital NT$10,000,000)");
    T_LINE(text, "Realized P&L so far: -NT$12,346 | Unrealized P&L on current holdings: -NT$183,978");
    T_NOT_CONTAINS(text, "received in cash so far");
    T_ORDER(text, "Stock holdings at today's close", "Dividends and capital returns owed");
    T_ORDER(text, "Dividends and capital returns owed", "Total account value");
    T_LINE(text, fmt("%s | dividend NT$10,000 to be paid on %s", HOLDING_2330, D(PAY_IDX)));
    /* Event section, between the account and the decisions. */
    T_CONTAINS(text, fmt("\n\n## Dividends and other corporate actions on your holdings\n\n"
                         "%s: 2330 went ex-dividend: NT$5.000012 per share on your 2,000 shares, NT$10,000, to be "
                         "paid on %s.\n\n## Your recent decisions\n\n",
                         D(T_IDX), D(PAY_IDX)));
    T_ORDER(text, "## Your account", "## Dividends and other corporate actions");
    free(text);

    int64_t receivable = -1, cash = 0;
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], f.in.account_json, PORTFOLIO_JSON, &cash, NULL, NULL,
                                    NULL, &receivable) == 0);
    T_ASSERT_EQ_I64(receivable, NTD(10000));
    T_ASSERT_EQ_I64(cash, 70000005000LL);
    fixture_free(&f);
}

static void test_ca_day_after_ex_date(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_2330_dividend(&f, T_IDX - 1, PAY_IDX);
    lrow_t rows[] = {lrow_2330_dividend(T_IDX - 1, PAY_IDX, false)};
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, NTD(10000));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, PAY_IDX);
    /* The table note is for the ex-date itself only. */
    T_LINE(text, ROW_2330);
    T_NOT_CONTAINS(text, "ex-dividend today");
    /* Still owed, still in the total, and yesterday's event still listed. */
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$10,000");
    T_CONTAINS(text, "Total account value (cash, stock holdings and the amount owed to you): NT$9,166,011");
    T_LINE(text, fmt("%s | dividend NT$10,000 to be paid on %s", HOLDING_2330, D(PAY_IDX)));
    T_LINE(text, fmt("%s: 2330 went ex-dividend: NT$5.000012 per share on your 2,000 shares, NT$10,000, to be paid "
                     "on %s.",
                     D(T_IDX - 1), D(PAY_IDX)));
    free(text);
    fixture_free(&f);
}

static void test_ca_payment_day(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_2330_dividend(&f, 61, T_IDX);
    lrow_t rows[] = {lrow_2330_dividend(61, T_IDX, true)};
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, 0); /* the bank has moved it into cash */
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_NOT_CONTAINS(text, "owed to you");
    T_LINE(text, "Total account value: NT$9,156,011 (-8.44% since the start; starting capital NT$10,000,000)");
    T_LINE(text, "Dividends and capital returns received in cash so far: NT$10,000");
    T_ORDER(text, "Realized P&L so far", "Dividends and capital returns received");
    T_CONTAINS(text, "Dividends and capital returns received in cash so far: NT$10,000\n\nHoldings:\n");
    T_LINE(text, HOLDING_2330); /* nothing owed on the holding any more */
    T_LINE(text, fmt("%s: 2330 went ex-dividend: NT$5.000012 per share on your 2,000 shares, NT$10,000, paid on %s.",
                     D(61), D(T_IDX)));
    T_LINE(text, fmt("%s: NT$10,000 dividend from 2330 was paid into your cash.", D(T_IDX)));
    T_ORDER(text, fmt("%s: 2330 went ex-dividend", D(61)), fmt("%s: NT$10,000 dividend", D(T_IDX)));
    free(text);
    fixture_free(&f);
}

static void test_ca_no_payment_date(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_2330_dividend(&f, T_IDX, -1);
    lrow_t rows[] = {lrow_2330_dividend(T_IDX, -1, false)}; /* APPLIED, needs_review: never credited */
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, NTD(10000));
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, fmt("%s | dividend NT$10,000, payment date not announced", HOLDING_2330));
    T_LINE(text, fmt("%s: 2330 went ex-dividend: NT$5.000012 per share on your 2,000 shares, NT$10,000, payment "
                     "date not announced.",
                     D(T_IDX)));
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$10,000");
    free(text);
    fixture_free(&f);
}

static void test_ca_stock_dividend_and_capital_reduction(void) {
    fixture_t f;
    ca_fixture_init(&f);
    /* 6666: 10% stock dividend two days ago; 1101: capital reduction today,
     * 0.6 new shares per old share and NT$4 per share returned. The
     * portfolio is the bank's, after both events. */
    add_ca(f.market, (ca_spec_t){.event_id = "sd6666", .ticker = "6666", .type = "stock_dividend",
                                 .ex_date = g_cal[64], .stock = E12(0, 100000)});
    add_ca(f.market, (ca_spec_t){.event_id = "cr1101", .ticker = "1101", .type = "capital_reduction",
                                 .ex_date = g_cal[T_IDX], .exchange = E12(0, 600000), .cash_return = E12(4, 0),
                                 .payment = g_cal[PAY_IDX]});
    lrow_t rows[] = {
        {.event_id = "sd6666", .ticker = "6666", .type = "stock_dividend", .ex_date = g_cal[64], .shares_held = 2000,
         .shares_after = 2200, .avg_before = 499940, .avg_after = 454491},
        {.event_id = "cr1101", .ticker = "1101", .type = "capital_reduction", .ex_date = g_cal[T_IDX],
         .payment_date = g_cal[PAY_IDX], .shares_held = 1000, .shares_after = 600, .avg_before = 400000,
         .avg_after = 600000, .entitlement_ntd = 4000},
    };
    set_ledger(&f, rows, 2);
    set_account_receivable(&f, NTD(4000));
    f.in.portfolio_json = "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":11000000},"
                          "{\"ticker\":\"6666\",\"market\":\"TWSE\",\"shares\":2200,\"average_cost_scaled\":454491},"
                          "{\"ticker\":\"1101\",\"market\":\"TWSE\",\"shares\":600,\"average_cost_scaled\":600000}]";
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, PAY_IDX);
    T_LINE(text, "1101 | TWSE | 台泥 | 45.00 | +12.50% | +12.50% | +12.50% | +12.50% | 45.00 | 40.00 | 1.00x | "
                 "capital change effective today");
    assert_stock_table_shape(text);
    T_LINE(text, fmt("%s: 6666 went ex-rights (stock dividend): your 2,000 shares became 2,200 and your average cost "
                     "went from 49.99 to 45.45.",
                     D(64)));
    T_LINE(text, fmt("%s: 1101 reduced its capital: NT$4.00 per share returned on your 1,000 shares, NT$4,000, to be "
                     "paid on %s; your 1,000 shares became 600 and your average cost went from 40.00 to 60.00.",
                     D(T_IDX), D(PAY_IDX)));
    T_ORDER(text, fmt("%s: 6666", D(64)), fmt("%s: 1101", D(T_IDX)));
    T_LINE(text, fmt("  1101 TWSE 台泥: 600 shares | average cost 60.00 | today's close 45.00 | unrealized -NT$9,000 "
                     "(-25.00%%) | held since %s (1 trading day) | capital return NT$4,000 to be paid on %s",
                     D(65), D(PAY_IDX)));
    T_CONTAINS(text, "  6666 TWSE 冷門股: 2,200 shares | average cost 45.45 |");
    T_NOT_CONTAINS(text, "2,200 shares | average cost 45.45 | last close 55.51 (from 2026-04-02, did not trade today) "
                         "| unrealized +NT$22,113 (+22.13%) | held since 2026-02-16 (36 trading days) |");
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$4,000");
    free(text);
    fixture_free(&f);
}

static void test_ca_share_conversion(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_ca(f.market, (ca_spec_t){.event_id = "cv6666", .ticker = "6666", .type = "share_conversion",
                                 .ex_date = g_cal[63], .exchange = E12(0, 900000), .target_ticker = "2603"});
    /* A conversion today of a stock in the table (not held). */
    add_ca(f.market, (ca_spec_t){.event_id = "cv3333", .ticker = "3333", .type = "share_conversion",
                                 .ex_date = g_cal[T_IDX], .exchange = E12(1, 0), .target_ticker = "3334"});
    lrow_t rows[] = {{.event_id = "cv6666", .ticker = "6666", .type = "share_conversion", .ex_date = g_cal[63],
                      .shares_held = 2000, .shares_after = 0, .new_ticker = "2603", .new_shares = 1800,
                      .avg_before = 499940, .avg_after = 555489}};
    set_ledger(&f, rows, 1);
    f.in.portfolio_json = "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":11000000},"
                          "{\"ticker\":\"2603\",\"market\":\"TWSE\",\"shares\":1800,\"average_cost_scaled\":555489}]";
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, fmt("%s: 6666 was converted into 2603: your 2,000 shares of 6666 became 1,800 shares of 2603, at an "
                     "average cost of 55.55.",
                     D(63)));
    T_LINE(text, "3333 | TWSE | 間歇股 | 150.00 | +0.00% | +0.00% | +0.00% | n/a | 150.00 | 150.00 | 2.00x | share "
                 "conversion into 3334 effective today");
    T_NOT_CONTAINS(text, "owed to you");
    assert_stock_table_shape(text);
    free(text);
    fixture_free(&f);
}

static void test_ca_needs_review_not_applied(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_ca(f.market, (ca_spec_t){.event_id = "sd2330", .ticker = "2330", .type = "stock_dividend",
                                 .ex_date = g_cal[T_IDX]}); /* ratio empty */
    add_ca(f.market, (ca_spec_t){.event_id = "cs1101", .ticker = "1101", .type = "cash_and_stock_dividend",
                                 .ex_date = g_cal[65], .cash = E12(1, 500000), .payment = g_cal[PAY_IDX]});
    lrow_t rows[] = {
        {.event_id = "sd2330", .ticker = "2330", .type = "stock_dividend", .status = "UNHANDLED_MISSING_FIELD",
         .ex_date = g_cal[T_IDX], .shares_held = 2000, .shares_after = 2000, .avg_before = 11000000,
         .avg_after = 11000000},
        /* Cash part applied, stock ratio missing. */
        {.event_id = "cs1101", .ticker = "1101", .type = "cash_and_stock_dividend", .status = "PARTIAL_MISSING_FIELD",
         .ex_date = g_cal[65], .payment_date = g_cal[PAY_IDX], .shares_held = 1000, .shares_after = 1000,
         .avg_before = 400000, .avg_after = 400000, .entitlement_ntd = 1500},
    };
    set_ledger(&f, rows, 2);
    set_account_receivable(&f, NTD(1500));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, PAY_IDX);
    T_LINE(text, fmt("%s: 2330 had a stock dividend, but your account was not adjusted for it: your shares, average "
                     "cost and cash are unchanged.",
                     D(T_IDX)));
    T_NOT_CONTAINS(text, "2330 went ex-rights");
    T_NOT_CONTAINS(text, "became");
    T_LINE(text, fmt("%s: 1101 went ex-dividend and ex-rights: NT$1.50 per share on your 1,000 shares, NT$1,500, to be "
                     "paid on %s. Part of this event could not be applied to your account.",
                     D(65), D(PAY_IDX)));
    /* The market still went ex-rights today: the table says so. */
    T_LINE(text, fmt("%s | ex-rights today (stock dividend)", ROW_2330));
    T_LINE(text, HOLDING_2330); /* nothing owed on 2330 */
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$1,500");
    free(text);
    fixture_free(&f);
}

/* Final cash amount announced after the ex-date: the indicative amount
 * until T is after the announcement date. */
static void test_ca_indicative_amount(void) {
    fixture_t f;
    ca_fixture_init(&f);
    ca_spec_t late = {.event_id = "late2330", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[T_IDX],
                      .cash = E12(15, 456789) + 610000LL, /* 15.45678961 */
                      .indicative = E12(15, 123456), .announced = g_cal[70], .payment = g_cal[PAY_IDX]};
    add_ca(f.market, late);
    lrow_t rows[] = {{.event_id = "late2330", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[T_IDX],
                      .payment_date = g_cal[PAY_IDX], .shares_held = 2000, .shares_after = 2000,
                      .avg_before = 11000000, .avg_after = 11000000, .entitlement_ntd = 30246, /* floor(2,000 x 15.123456) */
                      .indicative = true}};
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, NTD(30246));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, PAY_IDX);
    T_LINE(text, fmt("%s | ex-dividend today, NT$15.123456 per share (indicative, final amount not yet announced)",
                     ROW_2330));
    T_LINE(text, fmt("%s | dividend NT$30,246 (indicative, final amount not yet announced) to be paid on %s",
                     HOLDING_2330, D(PAY_IDX)));
    T_LINE(text, fmt("%s: 2330 went ex-dividend: NT$15.123456 per share on your 2,000 shares, NT$30,246 (indicative, "
                     "final amount not yet announced), to be paid on %s.",
                     D(T_IDX), D(PAY_IDX)));
    T_NOT_CONTAINS(text, "15.45678961");
    T_NOT_CONTAINS(text, "30,913");
    assert_stock_table_shape(text);
    free(text);

    /* Announced today: not yet past, still indicative. */
    exec_ok(f.market, fmt("UPDATE corporate_actions SET cash_amount_announced_date = %lld;", (long long)g_cal[T_IDX]));
    text = build(&f.in);
    T_CONTAINS(text, "| ex-dividend today, NT$15.123456 per share (indicative, final amount not yet announced)");
    T_NOT_CONTAINS(text, "15.45678961");
    free(text);

    /* Announced before today: the final amount (more than six decimals). */
    exec_ok(f.market, fmt("UPDATE corporate_actions SET cash_amount_announced_date = %lld;", (long long)g_cal[65]));
    rows[0].indicative = false;
    rows[0].entitlement_ntd = 30913; /* floor(2,000 x 15.45678961) */
    set_ledger(&f, rows, 1);
    set_account_receivable(&f, NTD(30913));
    text = build(&f.in);
    T_LINE(text, fmt("%s | ex-dividend today, NT$15.45678961 per share", ROW_2330));
    T_LINE(text, fmt("%s: 2330 went ex-dividend: NT$15.45678961 per share on your 2,000 shares, NT$30,913, to be paid "
                     "on %s.",
                     D(T_IDX), D(PAY_IDX)));
    T_NOT_CONTAINS(text, "indicative");
    T_NOT_CONTAINS(text, "15.123456");
    free(text);

    /* Not yet announced and no indicative amount: no number at all. */
    exec_ok(f.market, fmt("UPDATE corporate_actions SET cash_amount_announced_date = %lld, "
                          "indicative_cash_dividend_e12 = NULL;",
                          (long long)g_cal[70]));
    f.in.corporate_actions_json = "[]";
    text = build(&f.in);
    T_LINE(text, fmt("%s | ex-dividend today, amount not yet final", ROW_2330));
    T_NOT_CONTAINS(text, "15.45678961");
    free(text);
    fixture_free(&f);
}

/* Stocks in the table that are not held: a note on the row and nothing
 * else anywhere. */
static void test_ca_table_notes_not_held(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_ca(f.market, (ca_spec_t){.event_id = "d2317", .ticker = "2317", .type = "cash_dividend",
                                 .ex_date = g_cal[T_IDX], .cash = E12(3, 500000), .payment = g_cal[70]});
    f.in.corporate_actions_json = "[]";
    char *text = build(&f.in);
    char *expected = golden_with("0.29x\n", "0.29x | ex-dividend today, NT$3.50 per share\n");
    if (strcmp(text, expected) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden + note", "", text);
    free(expected);
    free(text);

    /* Every kind of note; a zero ratio is no event; other days give none. */
    add_ca(f.market, (ca_spec_t){.event_id = "cs2603", .ticker = "2603", .type = "cash_and_stock_dividend",
                                 .ex_date = g_cal[T_IDX], .cash = E12(1, 0), .stock = E12(0, 50000)});
    add_ca(f.market, (ca_spec_t){.event_id = "sd4444", .ticker = "4444", .type = "stock_dividend",
                                 .ex_date = g_cal[T_IDX], .stock = NOV}); /* ratio empty */
    exec_ok(f.market, "UPDATE corporate_actions SET stock_dividend_ratio_e12 = 0 WHERE event_id = 'sd4444';");
    add_ca(f.market, (ca_spec_t){.event_id = "pv9999", .ticker = "9999", .type = "par_value_change",
                                 .ex_date = g_cal[T_IDX], .exchange = E12(0, 250000)});
    add_ca(f.market, (ca_spec_t){.event_id = "x5555", .ticker = "5555", .market = "TPEX", .type = "rights_issue",
                                 .ex_date = g_cal[T_IDX]});
    add_ca(f.market, (ca_spec_t){.event_id = "sd3333", .ticker = "3333", .type = "stock_dividend",
                                 .ex_date = g_cal[T_IDX - 1], .stock = E12(0, 100000)});
    text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, "2603 | TWSE | 長榮 | 200.00 | +0.00% | +0.00% | +0.00% | n/a | 200.00 | 200.00 | 1.00x | "
                 "ex-dividend and ex-rights today, NT$1.00 per share plus a stock dividend");
    T_LINE(text, "4444 | TWSE | 舊熱門 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.00x");
    T_LINE(text, "9999 | TWSE | 未來股 | 10.00 | +0.00% | +0.00% | +0.00% | +0.00% | 10.00 | 10.00 | 1.00x | "
                 "capital change effective today");
    T_LINE(text, "5555 | TPEX | 新股 | 60.00 | +25.00% | +20.00% | n/a | n/a | 60.00 | 48.00 | 2.00x | corporate "
                 "action effective today");
    T_LINE(text, "3333 | TWSE | 間歇股 | 150.00 | +0.00% | +0.00% | +0.00% | n/a | 150.00 | 150.00 | 2.00x");
    T_NOT_CONTAINS(text, "## Dividends and other corporate actions");
    T_NOT_CONTAINS(text, "owed to you");
    /* The existing sentence stays. */
    T_LINE(text, fmt("Price history starts on %s. Prices are not adjusted for dividends or splits. No news is "
                     "provided.",
                     D(0)));
    assert_stock_table_shape(text);
    free(text);
    fixture_free(&f);
}

/* Events listed are those of the decisions window (here 6 trading days,
 * idx 60..65) and today; older ones still count in the totals. */
static void test_ca_window(void) {
    fixture_t f;
    ca_fixture_init(&f);
    lrow_t rows[] = {
        /* Paid long ago: only in "received so far". */
        {.event_id = "old", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[50], .payment_date = g_cal[55],
         .shares_held = 2000, .shares_after = 2000, .entitlement_ntd = 2000, .credited_ntd = 2000, .paid = true},
        /* Ex-date before the window, payment inside it. */
        {.event_id = "edge", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[59], .payment_date = g_cal[62],
         .shares_held = 2000, .shares_after = 2000, .entitlement_ntd = 1000, .credited_ntd = 1000, .paid = true},
        /* First day of the window. */
        {.event_id = "first", .ticker = "6666", .type = "stock_dividend", .status = "UNHANDLED_ZERO_ENTITLEMENT",
         .ex_date = g_cal[60], .shares_held = 2000, .shares_after = 2000},
    };
    set_ledger(&f, rows, 3);
    char *text = build(&f.in);
    assert_no_leak(text, T_IDX);
    T_LINE(text, "Dividends and capital returns received in cash so far: NT$3,000");
    T_NO_LINE_PREFIX(text, fmt("%s: ", D(50)));
    T_NO_LINE_PREFIX(text, fmt("%s: ", D(55)));
    T_NO_LINE_PREFIX(text, fmt("%s: 2330 went", D(59)));
    T_LINE(text, fmt("%s: NT$1,000 dividend from 2330 was paid into your cash.", D(62)));
    T_LINE(text, fmt("%s: 6666 had a stock dividend, but your account was not adjusted for it: your shares, average "
                     "cost and cash are unchanged.",
                     D(60)));
    T_ORDER(text, fmt("%s: 6666", D(60)), fmt("%s: NT$1,000", D(62)));
    free(text);

    /* Default window (5 days, idx 61..65): idx 60 drops out. */
    f.in.recent_days = 0;
    text = build(&f.in);
    T_NO_LINE_PREFIX(text, fmt("%s: 6666", D(60)));
    T_LINE(text, fmt("%s: NT$1,000 dividend from 2330 was paid into your cash.", D(62)));
    free(text);

    /* Only old events: no section, no heading, no extra blank line. */
    f.in.recent_days = 6;
    set_ledger(&f, rows, 1);
    text = build(&f.in);
    char *expected = golden_with("-NT$183,978\n\n",
                                 "-NT$183,978\nDividends and capital returns received in cash so far: NT$2,000\n\n");
    if (strcmp(text, expected) != 0) dump_and_fail(__FILE__, __LINE__, "differs from golden + received", "", text);
    free(expected);
    free(text);
    fixture_free(&f);

    /* Never before the first backtest day (warm-up starts at idx 63 here). */
    warmup_fixture_init(&f, 63);
    exec_ok(f.market, CORPORATE_ACTIONS_SCHEMA_SQL);
    set_ledger(&f, rows + 2, 1);
    text = build(&f.in);
    T_NOT_CONTAINS(text, "## Dividends and other corporate actions");
    free(text);
    fixture_free(&f);
}

/* Older bank: no ledger endpoint, or no receivable field. */
static void test_ca_older_bank(void) {
    fixture_t f;
    ca_fixture_init(&f);
    add_2330_dividend(&f, T_IDX, PAY_IDX);
    f.in.corporate_actions_json = NULL;
    set_account_receivable(&f, NTD(10000));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, -1);
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$10,000");
    T_CONTAINS(text, "Total account value (cash, stock holdings and the amount owed to you): NT$9,166,011");
    T_LINE(text, HOLDING_2330); /* nothing per holding without the ledger */
    T_NOT_CONTAINS(text, "## Dividends and other corporate actions");
    T_LINE(text, fmt("%s | ex-dividend today, NT$5.000012 per share", ROW_2330)); /* market data still known */
    free(text);

    /* No receivable field at all: 0 (the golden's ACCOUNT_JSON has none). */
    int64_t receivable = -1;
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], ACCOUNT_JSON, PORTFOLIO_JSON, NULL, NULL, NULL, NULL,
                                    &receivable) == 0);
    T_ASSERT_EQ_I64(receivable, 0);
    set_account_receivable(&f, -5);
    T_ASSERT(snapshot_value_account(f.market, g_cal[T_IDX], f.in.account_json, PORTFOLIO_JSON, NULL, NULL, NULL, NULL,
                                    &receivable) == 0);
    T_ASSERT_EQ_I64(receivable, 0);
    fixture_free(&f);
}

/* Point-in-time: events with an ex-date after T, and payments dated after
 * T, planted in the ledger body and the market table, never appear. */
static void test_ca_future_events_never_shown(void) {
    fixture_t f;
    ca_fixture_init(&f);
    /* Market table: 2330 goes ex tomorrow, 2317 later, both with a
     * sentinel amount; an event whose market row is dated after T but
     * whose ledger row claims T (inconsistent) shows no per-share amount. */
    add_ca(f.market, (ca_spec_t){.event_id = "fut1", .ticker = "2330", .type = "cash_dividend",
                                 .ex_date = g_cal[T_IDX + 1], .cash = E12(4, 444444), .payment = g_cal[75]});
    add_ca(f.market, (ca_spec_t){.event_id = "fut2", .ticker = "2317", .type = "stock_dividend",
                                 .ex_date = g_cal[70], .stock = E12(0, 444444)});
    add_ca(f.market, (ca_spec_t){.event_id = "mismatch", .ticker = "1101", .type = "cash_dividend",
                                 .ex_date = g_cal[70], .cash = E12(4, 444444)});
    lrow_t rows[] = {
        /* Ex-date after T, with a sentinel amount. */
        {.event_id = "fut1", .ticker = "2330", .type = "cash_dividend", .ex_date = g_cal[T_IDX + 2],
         .payment_date = g_cal[75], .shares_held = 2000, .shares_after = 2000, .entitlement_ntd = 444444444},
        /* Ex-date long ago, marked paid, but its payment date is after T. */
        {.event_id = "futpay", .ticker = "6666", .type = "cash_dividend", .ex_date = g_cal[50],
         .payment_date = g_cal[T_IDX + 2], .shares_held = 2000, .shares_after = 2000, .entitlement_ntd = 444444444,
         .credited_ntd = 444444444, .paid = true},
        {.event_id = "mismatch", .ticker = "1101", .type = "cash_dividend", .ex_date = g_cal[T_IDX],
         .payment_date = 0, .shares_held = 1000, .shares_after = 1000, .entitlement_ntd = 4444},
    };
    set_ledger(&f, rows, 3);
    /* A later bank state would also report the future amounts as owed. */
    set_account_receivable(&f, NTD(444444444));
    char *text = build(&f.in);
    assert_no_leak_but_date(text, T_IDX, -1);
    T_NOT_CONTAINS(text, "ex-dividend today");
    T_NOT_CONTAINS(text, "ex-rights");
    T_NOT_CONTAINS(text, "was paid into your cash");
    T_NOT_CONTAINS(text, "received in cash");
    T_NOT_CONTAINS(text, "fut");
    T_NOT_CONTAINS(text, D(75));
    T_LINE(text, ROW_2330);
    T_LINE(text, "2317 | TWSE | 鴻海 | 100.00 | +0.00% | +0.00% | +0.00% | +0.00% | 100.00 | 100.00 | 0.29x");
    /* Owed comes from the checked ledger rows, not the account's figure. */
    T_LINE(text, "Dividends and capital returns owed to you, not yet paid: NT$4,444");
    T_LINE(text, fmt("%s: 1101 went ex-dividend: NT$4,444 dividend on your 1,000 shares, payment date not announced.",
                     D(T_IDX)));
    free(text);

    /* The ex-today scenario seen from an earlier day (T' = idx 63): the
     * event at idx 66 does not exist yet, whatever the bodies say. */
    add_2330_dividend(&f, T_IDX, PAY_IDX);
    lrow_t today_row[] = {lrow_2330_dividend(T_IDX, PAY_IDX, false)};
    set_ledger(&f, today_row, 1);
    set_account_receivable(&f, NTD(10000));
    f.in.day_index = 63;
    f.in.portfolio_json = "[{\"ticker\":\"2330\",\"market\":\"TWSE\",\"shares\":2000,\"average_cost_scaled\":11000000}]";
    text = build(&f.in);
    T_NOT_CONTAINS(text, "ex-dividend");
    T_NOT_CONTAINS(text, "owed to you");
    T_NOT_CONTAINS(text, "5.000012");
    T_NOT_CONTAINS(text, "NT$10,000 ");
    T_NOT_CONTAINS(text, "NT$10,000,\n");
    T_NOT_CONTAINS(text, "dividend NT$");
    T_NOT_CONTAINS(text, "went ex-");
    T_NOT_CONTAINS(text, D(T_IDX));
    T_NOT_CONTAINS(text, D(PAY_IDX));
    T_CONTAINS(text, "Total account value: ");
    free(text);
    fixture_free(&f);
}

/* ---- main --------------------------------------------------------------------- */

typedef struct {
    const char *name;
    void (*fn)(void);
} test_case_t;

/* No argument runs every case; an argument runs only the case with that name. */
int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    build_calendar();
    T_ASSERT(g_cal[T_IDX - 1] + 1 == g_cal[T_IDX]); /* T-1 is also the previous calendar day */

    static const test_case_t TESTS[] = {
        {"stock_bars_and_returns", test_stock_bars_and_returns},
        {"indices_point_in_time", test_indices_point_in_time},
        {"universe_selection", test_universe_selection},
        {"holdings_outside_universe", test_holdings_outside_universe},
        {"account_section", test_account_section},
        {"recent_decisions", test_recent_decisions},
        {"first_and_last_day", test_first_and_last_day},
        {"value_account", test_value_account},
        {"invalid_inputs", test_invalid_inputs},
        {"malformed_bodies", test_malformed_bodies},
        {"missing_tables", test_missing_tables},
        {"bank_records_after_today_ignored", test_bank_records_after_today_ignored},
        {"number_formatting", test_number_formatting},
        {"long_utf8_name", test_long_utf8_name},
        {"overflow_inputs", test_overflow_inputs},
        {"stock_table_no_lot_column", test_stock_table_no_lot_column},
        {"warmup_first_backtest_day", test_warmup_first_backtest_day},
        {"warmup_only_stock_not_in_universe", test_warmup_only_stock_not_in_universe},
        {"warmup_held_since_and_recent", test_warmup_held_since_and_recent},
        {"na_remark", test_na_remark},
        {"old_style_database_unchanged", test_old_style_database_unchanged},
        {"first_backtest_index_lookup", test_first_backtest_index_lookup},
        {"warmup_point_in_time", test_warmup_point_in_time},
        {"ca_no_events_unchanged", test_ca_no_events_unchanged},
        {"ca_ex_dividend_today", test_ca_ex_dividend_today},
        {"ca_day_after_ex_date", test_ca_day_after_ex_date},
        {"ca_payment_day", test_ca_payment_day},
        {"ca_no_payment_date", test_ca_no_payment_date},
        {"ca_stock_dividend_and_capital_reduction", test_ca_stock_dividend_and_capital_reduction},
        {"ca_share_conversion", test_ca_share_conversion},
        {"ca_needs_review_not_applied", test_ca_needs_review_not_applied},
        {"ca_indicative_amount", test_ca_indicative_amount},
        {"ca_table_notes_not_held", test_ca_table_notes_not_held},
        {"ca_window", test_ca_window},
        {"ca_older_bank", test_ca_older_bank},
        {"ca_future_events_never_shown", test_ca_future_events_never_shown},
    };
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t ran = 0;
    for (size_t i = 0; i < sizeof(TESTS) / sizeof(TESTS[0]); i++) {
        if (only != NULL && strcmp(only, TESTS[i].name) != 0) continue;
        ran++;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        TESTS[i].fn();
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ms = (double)(b.tv_sec - a.tv_sec) * 1000.0 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        printf("  ok  %-36s %7.2f ms\n", TESTS[i].name, ms);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double total_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (ran == 0) {
        fprintf(stderr, "no test case named %s\n", only);
        return 1;
    }
    printf("test_snapshot_builder: ALL TESTS PASSED (%zu cases, %.1f ms)\n", ran, total_ms);
    return 0;
}
