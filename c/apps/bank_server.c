/* _POSIX_C_SOURCE / _DEFAULT_SOURCE: setenv-family and friends are POSIX
 * extensions not declared under strict -std=c17. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * bank_server: the real Phase 5 HTTP server for the banking core.
 *
 * Process boundary (spec section 0): this binary is the ONLY process that
 * ever opens the SQLite banking database directly. Agents (and the
 * backtest orchestrator) talk to it exclusively over the HTTP API defined
 * in include/bank_api.h -- never via a shared SQLite file.
 *
 * Startup sequence:
 *   1. Open (creating if needed) the banking database at BANK_DB_PATH
 *      (default ./data/bank.sqlite) and apply sql/banking_schema.sql
 *      (idempotent CREATE TABLE IF NOT EXISTS -- safe on every restart,
 *      which is exactly what makes bank-side state durable/resumable
 *      across backtest_runner restarts; see apps/backtest_runner.c).
 *   2. If this database has never seen any market data, merge in the
 *      reference data produced by python/etl/load_market_sqlite.py
 *      (default ./data/market.sqlite) via ATTACH + INSERT OR IGNORE. This
 *      is how src/market.c -- which only knows how to query
 *      market_daily_bars/tradable_universe in whatever sqlite3* handle it
 *      is given -- ends up with real TWSE/TPEX price data in the SAME
 *      database as accounts/orders/trades, without python ever writing
 *      into the live operational database directly (python only ever
 *      writes the standalone, re-creatable data/market.sqlite; this merge
 *      step is a one-time, idempotent copy).
 *   2b. Independently of 2, if the bank's corporate_actions table is
 *      empty, copy corporate_actions from the same market database (added
 *      there by python/etl/load_corporate_actions.py). See
 *      seed_corporate_actions_if_empty().
 *   3. Seed agent accounts from the AGENT_ACCOUNTS env var (format
 *      "id1:password1,id2:password2,..."), skipping any that already
 *      exist (ACCOUNT_ERR_ALREADY_EXISTS is not an error on restart; an
 *      existing account keeps its balance). Starting cash is
 *      AGENT_CAPITAL_DEFAULT_TWD for everyone unless CAPITAL_TABLE_PATH
 *      names a per-agent table (include/agent_capital.h). With a table,
 *      an id it does not list is skipped with a warning, and any other
 *      table problem makes the server exit 1 before listening.
 *   4. Start the HTTP server (loopback-only, see http_server.h) and block
 *      serving requests until killed (SIGINT/SIGTERM).
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "account.h"
#include "agent_capital.h"
#include "bank_api.h"
#include "config.h"
#include "dbutil.h"
#include "http_server.h"
#include "money.h"

static volatile sig_atomic_t g_shutdown_requested = 0;
static http_server_t *g_server_for_signal = NULL;

static void handle_shutdown_signal(int signum) {
    (void)signum;
    g_shutdown_requested = 1;
    if (g_server_for_signal) http_server_stop(g_server_for_signal);
}

static const char *env_or_default(const char *name, const char *default_value) {
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0') ? v : default_value;
}

static int env_int_or_default(const char *name, int default_value) {
    const char *v = getenv(name);
    if (v == NULL || v[0] == '\0') return default_value;
    return atoi(v);
}

/* SQLite's ATTACH DATABASE statement has no bind-parameter form for the
 * filename (it must be a literal in the SQL text), so this path is
 * unavoidably string-interpolated below. market_db_path is only ever set
 * by whoever starts this process (the MARKET_DB_PATH environment
 * variable) -- never by anything reachable over the HTTP API -- so this is
 * not an externally-exploitable injection point. Still, doubling any
 * embedded single quotes is the correct, standard SQL-string escape and
 * costs nothing, so there is no reason to rely on "the operator wouldn't
 * do that" alone. Returns a heap-allocated, doubled-quote copy of `path`;
 * caller frees it. */
static char *sql_quote_escape(const char *path) {
    size_t len = strlen(path);
    size_t quotes = 0;
    for (size_t i = 0; i < len; i++) {
        if (path[i] == '\'') quotes++;
    }
    char *out = (char *)malloc(len + quotes + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (path[i] == '\'') out[j++] = '\'';
        out[j++] = path[i];
    }
    out[j] = '\0';
    return out;
}

/* Merges market_daily_bars/tradable_universe from market_db_path into db,
 * but only if db does not already have any market data (so this is a
 * cheap no-op on every restart after the first). See top-of-file comment. */
static void seed_market_data_if_empty(sqlite3 *db, const char *market_db_path) {
    sqlite3_stmt *stmt = NULL;
    int64_t existing_rows = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM market_daily_bars;", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) existing_rows = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (existing_rows != 0) {
        printf("[bank_server] market_daily_bars already has %lld row(s); skipping ETL merge\n",
               (long long)existing_rows);
        return;
    }

    char *escaped_path = sql_quote_escape(market_db_path);
    if (!escaped_path) {
        fprintf(stderr, "[bank_server] WARNING: out of memory escaping market_db_path; market data not loaded.\n");
        return;
    }
    char attach_sql[1024];
    snprintf(attach_sql, sizeof(attach_sql), "ATTACH DATABASE '%s' AS mkt;", escaped_path);
    free(escaped_path);
    char *errmsg = NULL;
    if (sqlite3_exec(db, attach_sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        fprintf(stderr, "[bank_server] WARNING: could not attach %s (%s); market data not loaded. "
                        "Run python/etl/load_market_sqlite.py first.\n",
                market_db_path, errmsg ? errmsg : "unknown error");
        if (errmsg) sqlite3_free(errmsg);
        return;
    }

    sqlite3_exec(db,
                 "INSERT OR IGNORE INTO market_daily_bars "
                 "(ticker, market, trade_date, open, high, low, close, volume, vwap, is_suspended, is_delisted) "
                 "SELECT ticker, market, trade_date, open, high, low, close, volume, vwap, is_suspended, is_delisted "
                 "FROM mkt.market_daily_bars;",
                 NULL, NULL, &errmsg);
    if (errmsg) {
        fprintf(stderr, "[bank_server] WARNING: market_daily_bars merge: %s\n", errmsg);
        sqlite3_free(errmsg);
        errmsg = NULL;
    }
    sqlite3_exec(db,
                 "INSERT OR IGNORE INTO tradable_universe (ticker, market, effective_from, effective_to, is_active) "
                 "SELECT ticker, market, effective_from, effective_to, is_active FROM mkt.tradable_universe;",
                 NULL, NULL, &errmsg);
    if (errmsg) {
        fprintf(stderr, "[bank_server] WARNING: tradable_universe merge: %s\n", errmsg);
        sqlite3_free(errmsg);
    }

    sqlite3_exec(db, "DETACH mkt;", NULL, NULL, NULL);

    sqlite3_stmt *count_stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM market_daily_bars;", -1, &count_stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(count_stmt) == SQLITE_ROW) {
            printf("[bank_server] merged %lld market_daily_bars row(s) from %s\n",
                   (long long)sqlite3_column_int64(count_stmt, 0), market_db_path);
        }
        sqlite3_finalize(count_stmt);
    }
}

static int64_t count_rows(sqlite3 *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    int64_t n = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    return n;
}

/* Copies corporate_actions from market_db_path (written there by
 * python/etl/load_corporate_actions.py) into the bank's own table. This is
 * checked separately from the bars on purpose: a bank database created
 * before corporate actions existed already has bars, so tying this to
 * "market_daily_bars is empty" would never seed it. The copy happens
 * whenever the bank's corporate_actions table is empty (and so is a no-op
 * on every later restart); a market database without the table only
 * produces a loud warning, and the bank then applies no corporate actions.
 * Accounts that were settled before the table was seeded start tracking
 * after their last settled order date (see include/corporate_actions.h). */
static void seed_corporate_actions_if_empty(sqlite3 *db, const char *market_db_path) {
    int64_t existing = count_rows(db, "SELECT COUNT(*) FROM corporate_actions;");
    if (existing != 0) {
        printf("[bank_server] corporate_actions already has %lld row(s); skipping corporate-action merge\n",
               (long long)existing);
        return;
    }
    /* ATTACH would create an empty file at a wrong path; say so instead. */
    FILE *probe = fopen(market_db_path, "rb");
    if (!probe) {
        fprintf(stderr, "[bank_server] WARNING: %s not found; corporate actions NOT loaded.\n", market_db_path);
        return;
    }
    fclose(probe);
    char *escaped_path = sql_quote_escape(market_db_path);
    if (!escaped_path) {
        fprintf(stderr, "[bank_server] WARNING: out of memory; corporate actions not loaded.\n");
        return;
    }
    char attach_sql[1024];
    snprintf(attach_sql, sizeof(attach_sql), "ATTACH DATABASE '%s' AS camkt;", escaped_path);
    free(escaped_path);
    char *errmsg = NULL;
    if (sqlite3_exec(db, attach_sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        fprintf(stderr, "[bank_server] WARNING: could not attach %s (%s); corporate actions NOT loaded.\n",
                market_db_path, errmsg ? errmsg : "unknown error");
        if (errmsg) sqlite3_free(errmsg);
        return;
    }
    if (count_rows(db, "SELECT COUNT(*) FROM camkt.sqlite_master WHERE type = 'table' AND name = 'corporate_actions';") !=
        1) {
        fprintf(stderr,
                "[bank_server] WARNING: %s has no corporate_actions table; dividends, splits and capital changes "
                "will NOT be applied. Run python/etl/load_corporate_actions.py --db %s first.\n",
                market_db_path, market_db_path);
        sqlite3_exec(db, "DETACH camkt;", NULL, NULL, NULL);
        return;
    }
    sqlite3_exec(db,
                 "INSERT OR IGNORE INTO corporate_actions (event_id, market, ticker, ex_date, action_type, "
                 "cash_dividend_e12, stock_dividend_ratio_e12, share_exchange_ratio_e12, cash_return_per_share_e12, "
                 "indicative_cash_dividend_e12, cash_amount_announced_at, cash_amount_announced_date, payment_date, "
                 "share_delivery_date, share_tradable_date, target_market, target_ticker, announced_date, currency, "
                 "quality_status) "
                 "SELECT event_id, market, ticker, ex_date, action_type, cash_dividend_e12, stock_dividend_ratio_e12, "
                 "share_exchange_ratio_e12, cash_return_per_share_e12, indicative_cash_dividend_e12, "
                 "cash_amount_announced_at, cash_amount_announced_date, payment_date, share_delivery_date, "
                 "share_tradable_date, target_market, target_ticker, announced_date, currency, quality_status "
                 "FROM camkt.corporate_actions;",
                 NULL, NULL, &errmsg);
    if (errmsg) {
        fprintf(stderr, "[bank_server] WARNING: corporate_actions merge: %s\n", errmsg);
        sqlite3_free(errmsg);
    }
    sqlite3_exec(db, "DETACH camkt;", NULL, NULL, NULL);
    printf("[bank_server] merged %lld corporate_actions row(s) from %s\n",
           (long long)count_rows(db, "SELECT COUNT(*) FROM corporate_actions;"), market_db_path);
}

/* One AGENT_ACCOUNTS entry and the capital resolved for it. */
typedef struct {
    char *account_id;
    char *password;
    agent_capital_status_t status;
    int64_t capital_scaled;
} seed_entry_t;

/* Parses AGENT_ACCOUNTS="id1:pw1,id2:pw2" and account_create()s any that
 * don't already exist, each with the starting capital from
 * agent_capital_lookup() (control setting: AGENT_CAPITAL_DEFAULT_TWD for
 * everyone; CAPITAL_TABLE_PATH set: that agent's row).
 *
 * Two passes: every capital is resolved before any account is created, so
 * a broken table stops the server without having opened half of the
 * accounts with table amounts. Returns 0 on success, -1 on a fatal table
 * error (already printed). An id the table does not list is not fatal: it
 * is skipped with a warning, because AGENT_ACCOUNTS may still carry old
 * ids (e.g. agent1) that will never be in the table. */
static int seed_agent_accounts(sqlite3 *db, const char *accounts_spec, const char *capital_table_path) {
    if (!accounts_spec || accounts_spec[0] == '\0') return 0;

    char *copy = strdup(accounts_spec);
    if (!copy) {
        fprintf(stderr, "[bank_server] out of memory parsing AGENT_ACCOUNTS\n");
        return -1;
    }
    size_t cap = 1;
    for (const char *p = accounts_spec; *p != '\0'; p++) {
        if (*p == ',') cap++;
    }
    seed_entry_t *entries = (seed_entry_t *)calloc(cap, sizeof(seed_entry_t));
    if (!entries) {
        free(copy);
        fprintf(stderr, "[bank_server] out of memory parsing AGENT_ACCOUNTS\n");
        return -1;
    }

    /* Pass 1: parse and resolve. Entries point into `copy`. */
    size_t count = 0;
    int fatal = 0;
    char *saveptr_outer = NULL;
    for (char *entry = strtok_r(copy, ",", &saveptr_outer); entry != NULL && count < cap;
         entry = strtok_r(NULL, ",", &saveptr_outer)) {
        char *colon = strchr(entry, ':');
        if (colon == NULL) continue;
        *colon = '\0';
        seed_entry_t *e = &entries[count++];
        e->account_id = entry;
        e->password = colon + 1;
        char *err = NULL;
        e->status = agent_capital_lookup(capital_table_path, e->account_id, &e->capital_scaled, &err);
        if (e->status == AGENT_CAPITAL_NOT_IN_TABLE) {
            fprintf(stderr, "[bank_server] WARNING: account '%s' is not in the capital table %s; not opening it\n",
                    e->account_id, capital_table_path);
        } else if (e->status != AGENT_CAPITAL_OK) {
            fprintf(stderr, "[bank_server] FATAL: cannot resolve the starting capital for '%s': %s\n",
                    e->account_id, err ? err : "unknown error");
            fatal = 1;
        }
        free(err);
        if (fatal) break;
    }

    /* Pass 2: open the accounts. */
    for (size_t i = 0; !fatal && i < count; i++) {
        seed_entry_t *e = &entries[i];
        if (e->status != AGENT_CAPITAL_OK) continue;
        char amount[48];
        agent_capital_format_twd(e->capital_scaled, amount, sizeof(amount));
        account_result_t rc = account_create(db, e->account_id, e->password, e->capital_scaled);
        if (rc == ACCOUNT_OK) {
            printf("[bank_server] seeded account '%s' with initial cash %s TWD\n", e->account_id, amount);
        } else if (rc == ACCOUNT_ERR_ALREADY_EXISTS) {
            /* A bank database created under one capital setting and reused
             * under the other is the main way a run ends up with the wrong
             * starting cash, so say plainly that the table was not applied
             * to this account. backtest_runner checks the actual balance. */
            if (capital_table_path != NULL) {
                printf("[bank_server] account '%s' already exists and keeps its current balance "
                       "(the capital table's %s TWD is not applied to existing accounts)\n",
                       e->account_id, amount);
            }
        } else {
            fprintf(stderr, "[bank_server] WARNING: failed to seed account '%s' (rc=%d)\n", e->account_id, rc);
        }
    }

    free(entries);
    free(copy);
    return fatal ? -1 : 0;
}

int main(void) {
    /* The server's output usually goes to a log file (see mac.sh), where
     * stdout would otherwise be block-buffered: the startup lines (which
     * capital setting is active, what each account was opened with) must
     * be readable while the server runs, and in order with stderr. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    const char *db_path = env_or_default("BANK_DB_PATH", "./data/bank.sqlite");
    const char *market_db_path = env_or_default("MARKET_DB_PATH", "./data/market.sqlite");
    int port = env_int_or_default("BANK_LISTEN_PORT", 8787);
    int64_t session_ttl_seconds = (int64_t)env_int_or_default("SESSION_TTL_SECONDS", 24 * 3600);

    sqlite3 *db = NULL;
    if (db_open_with_schema(db_path, BANKING_SCHEMA_SQL_PATH, &db) != 0) {
        fprintf(stderr, "[bank_server] failed to open/initialize database at %s\n", db_path);
        return 1;
    }

    seed_market_data_if_empty(db, market_db_path);
    seed_corporate_actions_if_empty(db, market_db_path);

    /* Starting capital: control setting unless CAPITAL_TABLE_PATH names a
     * table (see include/agent_capital.h). A broken table is fatal here,
     * before listening, so no agent can start trading against it. */
    const char *capital_table_path = agent_capital_table_path_from_env();
    if (capital_table_path != NULL) {
        printf("[bank_server] starting capital: per-agent table %s\n", capital_table_path);
    } else {
        char default_amount[48];
        printf("[bank_server] starting capital: control setting, %s TWD for every new account "
               "(CAPITAL_TABLE_PATH not set)\n",
               agent_capital_format_twd(AGENT_CAPITAL_DEFAULT_SCALED, default_amount, sizeof(default_amount)));
    }
    if (seed_agent_accounts(db, getenv("AGENT_ACCOUNTS"), capital_table_path) != 0) {
        sqlite3_close(db);
        return 1;
    }

    trading_config_t cfg;
    trading_config_from_env(&cfg);

    bank_api_ctx_t ctx;
    ctx.db = db;
    ctx.cfg = &cfg;
    ctx.session_ttl_seconds = session_ttl_seconds;
    const char *admin_token = env_or_default("ADMIN_TOKEN", "");
    strncpy(ctx.admin_token, admin_token, sizeof(ctx.admin_token) - 1);
    ctx.admin_token[sizeof(ctx.admin_token) - 1] = '\0';
    if (ctx.admin_token[0] == '\0') {
        printf("[bank_server] NOTE: ADMIN_TOKEN not set -- POST /admin/settle is disabled "
               "(backtest_runner will not be able to trigger settlement).\n");
    }

    http_server_t *server = http_server_create(port);
    if (!server) {
        fprintf(stderr, "[bank_server] failed to bind/listen on 127.0.0.1:%d\n", port);
        sqlite3_close(db);
        return 1;
    }
    g_server_for_signal = server;
    signal(SIGINT, handle_shutdown_signal);
    signal(SIGTERM, handle_shutdown_signal);

    printf("[bank_server] listening on http://127.0.0.1:%d (db=%s)\n", http_server_port(server), db_path);
    printf("[bank_server] this is a localhost-only, plaintext (no TLS) research service -- see "
           "include/http_server.h for why that is an acceptable simplification here.\n");

    int rc = http_server_run(server, bank_api_handle, &ctx);
    if (rc != 0 && !g_shutdown_requested) {
        fprintf(stderr, "[bank_server] http_server_run exited with error\n");
    }

    http_server_destroy(server);
    sqlite3_close(db);
    printf("[bank_server] shut down cleanly\n");
    return 0;
}
