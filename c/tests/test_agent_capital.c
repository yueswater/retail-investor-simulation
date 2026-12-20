/* mkdtemp/setenv/unsetenv are POSIX, not strict C17. _DARWIN_C_SOURCE
 * keeps them visible on macOS without the CMake build's
 * `-include sys/select.h`. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

/* These assertions are the test; never let a release build compile them out. */
#undef NDEBUG

/*
 * test_agent_capital.c
 *
 * Offline tests for src/agent_capital.c (which agent starts with how much
 * cash) and for the starting-capital record in the backtest state DB
 * (src/backtest_runner.c). All temporary files go under $TMPDIR (or
 * /tmp); nothing is written inside the repo. The state-DB tests use an
 * in-memory SQLite database.
 */
#include <assert.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_capital.h"
#include "backtest_runner.h"

/* ---- assertion helpers ---------------------------------------------------------- */

#define EXPECT_CONTAINS(hay, needle)                                                              \
    do {                                                                                          \
        const char *_h = (hay), *_n = (needle);                                                   \
        if (_h == NULL || strstr(_h, _n) == NULL) {                                               \
            fprintf(stderr, "%s:%d: expected [%s] to contain [%s]\n", __FILE__, __LINE__,         \
                    _h ? _h : "(null)", _n);                                                      \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

#define EXPECT_I64(actual, expected)                                                              \
    do {                                                                                          \
        long long _a = (long long)(actual), _e = (long long)(expected);                           \
        if (_a != _e) {                                                                           \
            fprintf(stderr, "%s:%d: expected %lld, got %lld\n", __FILE__, __LINE__, _e, _a);      \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

/* ---- temp files --------------------------------------------------------------- */

#define MAX_TEMP_FILES 64
static char g_temp_dir[512];
static char *g_temp_files[MAX_TEMP_FILES];
static size_t g_temp_file_count = 0;

static void temp_dir_create(void) {
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') base = "/tmp";
    size_t len = strlen(base);
    while (len > 1 && base[len - 1] == '/') len--;
    snprintf(g_temp_dir, sizeof(g_temp_dir), "%.*s/test_agent_capital_XXXXXX", (int)len, base);
    char *made = mkdtemp(g_temp_dir);
    assert(made != NULL);
}

/* Writes `content` to <temp dir>/<name>; returns the path (owned by the
 * registry, removed by temp_dir_remove()). */
static const char *write_temp_file(const char *name, const char *content) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", g_temp_dir, name);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, f) == n);
    fclose(f);
    for (size_t i = 0; i < g_temp_file_count; i++) {
        if (strcmp(g_temp_files[i], path) == 0) return g_temp_files[i];
    }
    assert(g_temp_file_count < MAX_TEMP_FILES);
    char *copy = (char *)malloc(strlen(path) + 1);
    assert(copy != NULL);
    memcpy(copy, path, strlen(path) + 1);
    g_temp_files[g_temp_file_count++] = copy;
    return copy;
}

static void temp_dir_remove(void) {
    for (size_t i = 0; i < g_temp_file_count; i++) {
        remove(g_temp_files[i]);
        free(g_temp_files[i]);
    }
    g_temp_file_count = 0;
    rmdir(g_temp_dir);
}

/* ---- lookup helpers --------------------------------------------------------------- */

#define TWD(x) ((int64_t)(x) * MONEY_SCALE)

/* Looks up `id` and asserts success with exactly `expected_twd`. */
static void expect_amount(const char *path, const char *id, int64_t expected_twd) {
    static char sentinel[] = "sentinel"; /* proves success resets *error_out */
    int64_t got = -1;
    char *err = sentinel;
    agent_capital_status_t st = agent_capital_lookup(path, id, &got, &err);
    if (st != AGENT_CAPITAL_OK) {
        fprintf(stderr, "lookup of %s in %s failed: %s\n", id, path ? path : "(control)", err ? err : "(null)");
        abort();
    }
    assert(err == NULL);
    EXPECT_I64(got, TWD(expected_twd));
}

/* Looks up `id`, asserts `expected_status` (an error), that no amount
 * came back (out is 0) and that the message mentions `needle`. */
static void expect_failure(const char *path, const char *id, agent_capital_status_t expected_status,
                           const char *needle) {
    assert(expected_status != AGENT_CAPITAL_OK);
    int64_t got = 12345;
    char *err = NULL;
    agent_capital_status_t st = agent_capital_lookup(path, id, &got, &err);
    if (st != expected_status) {
        fprintf(stderr, "lookup of %s in %s: expected status %d, got %d (%s)\n", id, path, (int)expected_status,
                (int)st, err ? err : "(null)");
        abort();
    }
    EXPECT_I64(got, 0);
    assert(err != NULL);
    EXPECT_CONTAINS(err, needle);
    free(err);
}

/* ---- control setting -------------------------------------------------------------- */

static void test_control_setting_is_the_default(void) {
    expect_amount(NULL, "neutral-01", AGENT_CAPITAL_DEFAULT_TWD);
    expect_amount("", "retail-99", AGENT_CAPITAL_DEFAULT_TWD);
    /* Any id, even one no table would ever list. */
    expect_amount(NULL, "agent1", AGENT_CAPITAL_DEFAULT_TWD);
    EXPECT_I64(AGENT_CAPITAL_DEFAULT_SCALED, 10000000LL * MONEY_SCALE);

    /* The env helper: unset and empty both mean control. */
    unsetenv(AGENT_CAPITAL_TABLE_ENV);
    assert(agent_capital_table_path_from_env() == NULL);
    setenv(AGENT_CAPITAL_TABLE_ENV, "", 1);
    assert(agent_capital_table_path_from_env() == NULL);
    setenv(AGENT_CAPITAL_TABLE_ENV, "/some/table.csv", 1);
    assert(strcmp(agent_capital_table_path_from_env(), "/some/table.csv") == 0);
    unsetenv(AGENT_CAPITAL_TABLE_ENV);
}

/* ---- valid tables ------------------------------------------------------------------- */

static void test_valid_table_lf_and_quoted(void) {
    const char *path = write_temp_file("valid.csv",
                                       "agent_id,initial_capital_twd\n"
                                       "neutral-01,1000000\n"
                                       "neutral-02,\"25000000\"\n"
                                       "neutral-03,007\n"
                                       "demographic-01,1000000\n");
    expect_amount(path, "neutral-01", 1000000);
    expect_amount(path, "neutral-02", 25000000); /* quoted cell */
    expect_amount(path, "neutral-03", 7);        /* leading zeros are just digits */
    expect_amount(path, "demographic-01", 1000000);
}

static void test_valid_table_crlf_bom_extra_columns(void) {
    const char *path = write_temp_file("crlf.csv",
                                       "\xEF\xBB\xBF"
                                       "agent_id,group,initial_capital_twd\r\n"
                                       "retail-01,\"a, b\",3000000\r\n"
                                       "\r\n"
                                       "retail-02,c,\"4000000\"\r\n");
    expect_amount(path, "retail-01", 3000000);
    expect_amount(path, "retail-02", 4000000);
}

static void test_paired_table(void) {
    const char *path = write_temp_file("paired.csv",
                                       "agent_id,initial_capital_twd\n"
                                       "neutral-01,2000000\n"
                                       "demographic-01,2000000\n"
                                       "retail-01,2000000\n"
                                       "neutral-02,30000000\n"
                                       "demographic-02,30000000\n"
                                       "retail-02,30000000\n");
    const char *profiles[] = {"neutral", "demographic", "retail"};
    for (int n = 1; n <= 2; n++) {
        int64_t first = 0;
        for (size_t p = 0; p < 3; p++) {
            char id[64];
            snprintf(id, sizeof(id), "%s-%02d", profiles[p], n);
            int64_t got = 0;
            char *err = NULL;
            assert(agent_capital_lookup(path, id, &got, &err) == AGENT_CAPITAL_OK);
            assert(err == NULL);
            if (p == 0) first = got;
            EXPECT_I64(got, first);
        }
        EXPECT_I64(first, n == 1 ? TWD(2000000) : TWD(30000000));
    }
}

/* ---- error cases ---------------------------------------------------------------------- */

static void test_unreadable_file(void) {
    char missing[1100];
    snprintf(missing, sizeof(missing), "%s/does-not-exist.csv", g_temp_dir);
    expect_failure(missing, "neutral-01", AGENT_CAPITAL_ERROR, "cannot read capital table");
    /* A directory cannot be read as a table either. */
    expect_failure(g_temp_dir, "neutral-01", AGENT_CAPITAL_ERROR, "capital table");
    const char *empty = write_temp_file("empty.csv", "");
    expect_failure(empty, "neutral-01", AGENT_CAPITAL_ERROR, "empty file");
}

static void test_missing_columns(void) {
    const char *no_id = write_temp_file("no_id.csv", "id,initial_capital_twd\nneutral-01,1000000\n");
    expect_failure(no_id, "neutral-01", AGENT_CAPITAL_ERROR, "no agent_id column");

    /* Wrong amount column: an error both for a listed id and for an
     * unlisted one, so bank_server cannot mistake a wrong file for "these
     * ids are just not in the table". */
    const char *no_amount = write_temp_file("no_amount.csv", "agent_id,capital\nneutral-01,1000000\n");
    expect_failure(no_amount, "neutral-01", AGENT_CAPITAL_ERROR, "no initial_capital_twd column");
    expect_failure(no_amount, "agent1", AGENT_CAPITAL_ERROR, "no initial_capital_twd column");

    /* The persona table is the most likely wrong file to point at. */
    const char *persona_like = write_temp_file("persona_like.csv", "agent_id,age,gender\ndemographic-01,35,F\n");
    expect_failure(persona_like, "demographic-01", AGENT_CAPITAL_ERROR, "no initial_capital_twd column");
}

static void test_not_in_table_and_duplicates(void) {
    const char *path = write_temp_file("dup.csv",
                                       "agent_id,initial_capital_twd\n"
                                       "neutral-01,1000000\n"
                                       "neutral-02,2000000\n"
                                       "neutral-01,1000000\n");
    /* Pins the not-found classification, which bank_server relies on to
     * skip old ids instead of stopping. */
    expect_failure(path, "agent1", AGENT_CAPITAL_NOT_IN_TABLE, "agent \"agent1\" is not in the capital table");
    /* An id is matched exactly, not as a prefix. */
    expect_failure(path, "neutral-0", AGENT_CAPITAL_NOT_IN_TABLE, "not in the capital table");
    expect_failure(path, "neutral-01", AGENT_CAPITAL_ERROR, "appears more than once");
    expect_amount(path, "neutral-02", 2000000);

    /* A ragged row breaks the table for every agent. */
    const char *ragged = write_temp_file("ragged.csv",
                                         "agent_id,initial_capital_twd\n"
                                         "neutral-01,1000000\n"
                                         "neutral-02,2000000,extra\n");
    expect_failure(ragged, "neutral-01", AGENT_CAPITAL_ERROR, "fields but the header has");
    expect_failure(ragged, "agent1", AGENT_CAPITAL_ERROR, "fields but the header has");
}

static void test_malformed_amounts(void) {
    const char *path = write_temp_file("bad.csv",
                                       "agent_id,initial_capital_twd\n"
                                       "empty,\n"
                                       "quoted-empty,\"\"\n"
                                       "space, 1000000\n"
                                       "trailing-space,\"1000000 \"\n"
                                       "plus,+1000000\n"
                                       "negative,-1000000\n"
                                       "decimal,1000000.5\n"
                                       "decimal-zero,1000000.0\n"
                                       "exponent,1e7\n"
                                       "separators,\"10,000,000\"\n"
                                       "words,ten million\n"
                                       "fullwidth,\xEF\xBC\x91\xEF\xBC\x90\n"
                                       "zero,0\n"
                                       "zeros,000\n"
                                       "good,5000000\n");
    expect_failure(path, "empty", AGENT_CAPITAL_ERROR, "empty initial_capital_twd");
    expect_failure(path, "quoted-empty", AGENT_CAPITAL_ERROR, "empty initial_capital_twd");
    const char *not_digits[] = {"space",     "trailing-space", "plus",  "negative", "decimal",
                                "decimal-zero", "exponent",    "separators", "words", "fullwidth"};
    for (size_t i = 0; i < sizeof(not_digits) / sizeof(not_digits[0]); i++) {
        expect_failure(path, not_digits[i], AGENT_CAPITAL_ERROR, "not a whole number of dollars in plain digits");
    }
    expect_failure(path, "zero", AGENT_CAPITAL_ERROR, "must be at least 1");
    expect_failure(path, "zeros", AGENT_CAPITAL_ERROR, "must be at least 1");
    /* The bad rows do not poison a good one: each row is judged alone. */
    expect_amount(path, "good", 5000000);
}

static void test_overflow_boundary(void) {
    /* INT64_MAX = 9223372036854775807, MONEY_SCALE = 10000. */
    EXPECT_I64(AGENT_CAPITAL_MAX_TWD, 922337203685477LL);
    const char *path = write_temp_file("big.csv",
                                       "agent_id,initial_capital_twd\n"
                                       "max,922337203685477\n"
                                       "max-plus-one,922337203685478\n"
                                       "max-leading-zeros,000922337203685477\n"
                                       "int64-max,9223372036854775807\n"
                                       "huge,99999999999999999999999999\n");
    expect_amount(path, "max", 922337203685477LL);
    expect_amount(path, "max-leading-zeros", 922337203685477LL);
    int64_t got = 0;
    assert(agent_capital_lookup(path, "max", &got, NULL) == AGENT_CAPITAL_OK);
    EXPECT_I64(got, 922337203685477LL * MONEY_SCALE);
    assert(got <= INT64_MAX);
    expect_failure(path, "max-plus-one", AGENT_CAPITAL_ERROR, "larger than the maximum");
    expect_failure(path, "int64-max", AGENT_CAPITAL_ERROR, "larger than the maximum");
    expect_failure(path, "huge", AGENT_CAPITAL_ERROR, "larger than the maximum");
}

static void test_bad_arguments(void) {
    int64_t got = 7;
    char *err = NULL;
    assert(agent_capital_lookup(NULL, NULL, &got, &err) == AGENT_CAPITAL_ERROR);
    EXPECT_I64(got, 0);
    assert(err != NULL);
    free(err);
    assert(agent_capital_lookup(NULL, "neutral-01", NULL, NULL) == AGENT_CAPITAL_ERROR);
    /* An empty id with a table: the CSV reader refuses to look it up. */
    const char *path = write_temp_file("args.csv", "agent_id,initial_capital_twd\nneutral-01,1\n");
    expect_failure(path, "", AGENT_CAPITAL_ERROR, "empty");
}

static void test_format_twd(void) {
    char buf[48];
    assert(strcmp(agent_capital_format_twd(AGENT_CAPITAL_DEFAULT_SCALED, buf, sizeof(buf)), "10,000,000") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(7), buf, sizeof(buf)), "7") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(999), buf, sizeof(buf)), "999") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(1000), buf, sizeof(buf)), "1,000") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(123456789), buf, sizeof(buf)), "123,456,789") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(-1234567), buf, sizeof(buf)), "-1,234,567") == 0);
    assert(strcmp(agent_capital_format_twd(0, buf, sizeof(buf)), "0") == 0);
    assert(strcmp(agent_capital_format_twd(TWD(AGENT_CAPITAL_MAX_TWD), buf, sizeof(buf)), "922,337,203,685,477") ==
           0);
    assert(strcmp(agent_capital_format_twd(INT64_MIN, buf, sizeof(buf)), "-922,337,203,685,477") == 0);
}

/* ---- state DB record ------------------------------------------------------------------ */

static sqlite3 *open_memory_db(void) {
    sqlite3 *db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    return db;
}

static void test_state_db_store_and_load(void) {
    sqlite3 *db = open_memory_db();
    assert(backtest_capital_ensure_schema(db) == 0);
    assert(backtest_capital_ensure_schema(db) == 0); /* idempotent */

    int64_t got = 99;
    assert(backtest_capital_load(db, "exp", "neutral-01", &got) == 0);
    EXPECT_I64(got, 99); /* untouched when there is no row */

    assert(backtest_capital_store(db, "exp", "neutral-01", TWD(2000000), "/t/capital.csv") == 0);
    assert(backtest_capital_load(db, "exp", "neutral-01", &got) == 1);
    EXPECT_I64(got, TWD(2000000));

    /* OR IGNORE: a second store never replaces the first value. */
    assert(backtest_capital_store(db, "exp", "neutral-01", TWD(10000000), "") == 0);
    assert(backtest_capital_load(db, "exp", "neutral-01", &got) == 1);
    EXPECT_I64(got, TWD(2000000));

    /* Keyed by (experiment_id, agent_id). */
    assert(backtest_capital_load(db, "other-exp", "neutral-01", &got) == 0);
    assert(backtest_capital_load(db, "exp", "retail-01", &got) == 0);

    /* The source is kept for audit; "" is the control setting. */
    sqlite3_stmt *stmt = NULL;
    assert(sqlite3_prepare_v2(db,
                              "SELECT capital_table_path FROM backtest_initial_capital "
                              "WHERE experiment_id = 'exp' AND agent_id = 'neutral-01';",
                              -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(stmt, 0), "/t/capital.csv") == 0);
    sqlite3_finalize(stmt);

    /* Without the schema, load reports an error rather than "no row". */
    sqlite3 *bare = open_memory_db();
    assert(backtest_capital_load(bare, "exp", "neutral-01", &got) == -1);
    sqlite3_close(bare);
    sqlite3_close(db);
}

static void test_state_db_resume_decision(void) {
    sqlite3 *db = open_memory_db();
    int64_t stored = 0;

    /* First start: records, schema created on demand. */
    assert(backtest_capital_record_or_check(db, "exp", "neutral-01", TWD(2000000), "/t/c.csv", &stored) ==
           BACKTEST_CAPITAL_RECORDED);
    EXPECT_I64(stored, TWD(2000000));

    /* Resume with the same amount. */
    stored = 0;
    assert(backtest_capital_record_or_check(db, "exp", "neutral-01", TWD(2000000), "/t/c.csv", &stored) ==
           BACKTEST_CAPITAL_UNCHANGED);
    EXPECT_I64(stored, TWD(2000000));

    /* Resume under the control setting after starting with a table. */
    assert(backtest_capital_record_or_check(db, "exp", "neutral-01", AGENT_CAPITAL_DEFAULT_SCALED, "", &stored) ==
           BACKTEST_CAPITAL_CHANGED);
    EXPECT_I64(stored, TWD(2000000));
    /* The mismatch did not overwrite the record. */
    int64_t got = 0;
    assert(backtest_capital_load(db, "exp", "neutral-01", &got) == 1);
    EXPECT_I64(got, TWD(2000000));

    /* Off by one dollar is still a change. */
    assert(backtest_capital_record_or_check(db, "exp", "neutral-01", TWD(2000001), "/t/c.csv", NULL) ==
           BACKTEST_CAPITAL_CHANGED);

    /* Another agent or experiment starts its own record. */
    assert(backtest_capital_record_or_check(db, "exp", "retail-01", AGENT_CAPITAL_DEFAULT_SCALED, "", NULL) ==
           BACKTEST_CAPITAL_RECORDED);
    assert(backtest_capital_record_or_check(db, "exp2", "neutral-01", AGENT_CAPITAL_DEFAULT_SCALED, "", NULL) ==
           BACKTEST_CAPITAL_RECORDED);

    /* A database that cannot be written reports an error, never "recorded". */
    sqlite3 *ro = NULL;
    assert(sqlite3_open_v2(":memory:", &ro, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    assert(backtest_capital_record_or_check(ro, "exp", "neutral-01", TWD(1), "", NULL) ==
           BACKTEST_CAPITAL_DB_ERROR);
    sqlite3_close(ro);

    sqlite3_close(db);
}

int main(void) {
    temp_dir_create();

    test_control_setting_is_the_default();
    test_valid_table_lf_and_quoted();
    test_valid_table_crlf_bom_extra_columns();
    test_paired_table();

    test_unreadable_file();
    test_missing_columns();
    test_not_in_table_and_duplicates();
    test_malformed_amounts();
    test_overflow_boundary();
    test_bad_arguments();
    test_format_twd();

    test_state_db_store_and_load();
    test_state_db_resume_decision();

    temp_dir_remove();
    printf("test_agent_capital: ALL TESTS PASSED\n");
    return 0;
}
