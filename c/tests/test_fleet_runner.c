/* mkdtemp, setenv, fork, kill and nanosleep are POSIX, not strict C17;
 * macOS only declares mkdtemp at the full Darwin level. Defined before
 * any header, including the supervisor source pulled in below. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

/*
 * test_fleet_runner.c
 *
 * apps/fleet_runner.c is a single-file program. Its pure functions and
 * its supervisor loop are static, so this test #includes the source with
 * FLEET_RUNNER_NO_MAIN defined (which drops its main()) and calls them
 * directly. Nothing has to be linked besides libc.
 *
 * The end-to-end cases run the real supervisor against a FAKE runner, a
 * small /bin/sh script this test writes into a private temp directory
 * under $TMPDIR (never the repo). Per call the fake appends one line
 *   <agent>|<days>|<profile>|<argc>|<password ok|bad>|<AGENT_ACCOUNTS set|unset>
 * to "calls" (it compares AGENT_PASSWORD with the expected value itself,
 * so the password is never written down), prints one line to stdout and
 * one to stderr, and exits with the status found in exit_<agent> (0 if
 * absent). FAKE_MODE=count makes it sit in a shared "running" directory
 * for a moment and record how many runners it saw there; FAKE_MODE=hang
 * makes it wait for SIGTERM. FAKE_MODE=spend first adds one row costing
 * FAKE_SPEND to the experiment log, by running this test binary as a
 * helper ("add-log-row"), and then waits like hang.
 *
 * Covers: AGENT_ACCOUNTS lookup, interleaved agent list, --agents list,
 * argument parsing and its errors; every agent run exactly once with the
 * right arguments and password; never more than --jobs children at once;
 * interleaved launch order with --jobs 1; a failing child reported
 * without stopping the rest (exit 1); an agent missing from
 * AGENT_ACCOUNTS counted failed with no child started; per-agent log
 * files holding the fake's stdout and stderr; no password in the
 * supervisor's output or in any log; --stagger-ms; SIGTERM stops
 * launching, terminates the running children's process groups, exits
 * 130 and leaves no process behind.
 *
 * Fleet spending ceiling (--max-fleet-cost-usd), against a small SQLite
 * experiment log this test writes itself: reading SUM(total_cost) with a
 * missing file or table counting as 0 and the file never created;
 * argument errors (bad amounts, EXPERIMENT_LOG_DB_PATH unset); a ceiling
 * already reached starts nobody and exits FLEET_EXIT_CEILING; a ceiling
 * crossed while agents run stops them and starts no more; spend under
 * the ceiling and a missing log let every agent run (exit 0); without
 * the option a log far over any amount changes nothing.
 */
/* The spend is read every 100 ms here instead of every 2 s, so the case
 * that crosses the ceiling mid-run stays fast. */
#define FLEET_COST_CHECK_MS 100L
#define FLEET_RUNNER_NO_MAIN
#include "../apps/fleet_runner.c"

#include <assert.h>
#include <dirent.h>
#include <limits.h>

static char g_root[512];   /* private temp dir for this test run */
static char g_fake[600];   /* the fake runner */
static char g_out[600];    /* supervisor output of the current case */

static const char k_fake_script[] =
    "#!/bin/sh\n"
    "d=\"$FAKE_DIR\"\n"
    "id=\"$1\"\n"
    "pw=bad\n"
    "[ \"${AGENT_PASSWORD-}\" = \"SECRET-$id-pw\" ] && pw=ok\n"
    "acc=set\n"
    "[ -z \"${AGENT_ACCOUNTS+x}\" ] && acc=unset\n"
    "echo \"$id|$2|$3|$#|$pw|$acc\" >> \"$d/calls\"\n"
    "echo \"$$\" >> \"$d/pids\"\n"
    "echo \"fake stdout for $id\"\n"
    "echo \"fake stderr for $id\" >&2\n"
    "case \"${FAKE_MODE-}\" in\n"
    "  count)\n"
    "    : > \"$d/running/$id\"\n"
    "    sleep 0.08\n"
    "    ls \"$d/running\" | wc -l | tr -d ' ' >> \"$d/counts\"\n"
    "    sleep 0.08\n"
    "    rm -f \"$d/running/$id\" ;;\n"
    "  hang)\n"
    "    trap 'echo \"$id\" >> \"$d/terms\"; exit 143' TERM\n"
    "    sleep 5 &\n"
    "    echo \"$!\" >> \"$d/pids\"\n"
    "    wait ;;\n"
    "  spend)\n"
    "    trap 'echo \"$id\" >> \"$d/terms\"; exit 143' TERM\n"
    "    \"$FAKE_HELPER\" add-log-row \"$EXPERIMENT_LOG_DB_PATH\" \"$FAKE_SPEND\"\n"
    "    sleep 5 &\n"
    "    echo \"$!\" >> \"$d/pids\"\n"
    "    wait ;;\n"
    "esac\n"
    "code=0\n"
    "[ -f \"$d/exit_$id\" ] && code=$(cat \"$d/exit_$id\")\n"
    "exit \"$code\"\n";

/* ---- helpers ------------------------------------------------------------------ */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fputs(text, f);
    fclose(f);
}

/* Whole file as a heap string, or NULL if it does not exist. */
static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    assert(buf != NULL);
    size_t n;
    while ((n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (cap - len - 1 == 0) {
            cap *= 2;
            buf = (char *)realloc(buf, cap);
            assert(buf != NULL);
        }
    }
    fclose(f);
    buf[len] = '\0';
    return buf;
}

static char *path_in(const char *dir, const char *name) {
    static char buf[4][1200];
    static int which = 0;
    which = (which + 1) % 4;
    snprintf(buf[which], sizeof(buf[which]), "%s/%s", dir, name);
    return buf[which];
}

static size_t count_lines(const char *text) {
    size_t n = 0;
    for (const char *p = text; p != NULL && *p != '\0'; p++) {
        if (*p == '\n') n++;
    }
    return n;
}

static void rm_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                char child[1200];
                snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
                rm_tree(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* A fresh, empty case directory with logs/ and running/ inside; FAKE_DIR
 * points at it. */
static const char *new_case(const char *name) {
    static char dir[700];
    snprintf(dir, sizeof(dir), "%s/%s", g_root, name);
    rm_tree(dir);
    assert(mkdir(dir, 0700) == 0);
    assert(ensure_dir(path_in(dir, "logs")) == 0);
    assert(ensure_dir(path_in(dir, "logs")) == 0); /* existing dir is fine */
    assert(mkdir(path_in(dir, "running"), 0700) == 0);
    setenv("FAKE_DIR", dir, 1);
    snprintf(g_out, sizeof(g_out), "%s/supervisor_out.txt", dir);
    return dir;
}

/* AGENT_ACCOUNTS with "SECRET-<id>-pw" for each listed id. */
static void make_accounts(char *buf, size_t size, const char *const *ids, size_t n) {
    buf[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        size_t used = strlen(buf);
        snprintf(buf + used, size - used, "%s%s:SECRET-%s-pw", i ? "," : "", ids[i], ids[i]);
    }
}

/* Parses argv (NULL-terminated) into opt; asserts success. */
static void parse_ok(const char *const *args, fleet_options_t *opt) {
    int argc = 0;
    while (args[argc] != NULL) argc++;
    char err[512] = "";
    int rc = fleet_parse_args(argc, (char *const *)args, NULL, opt, err, sizeof(err));
    if (rc != FLEET_PARSE_OK) fprintf(stderr, "parse failed: %s\n", err);
    assert(rc == FLEET_PARSE_OK);
}

static int run_supervisor(const fleet_options_t *opt, const char *accounts, fleet_stats_t *stats) {
    FILE *out = fopen(g_out, "w");
    assert(out != NULL);
    int rc = fleet_run(opt, accounts, out, stats);
    fclose(out);
    return rc;
}

/* No password may appear in the supervisor's output or in any log in logs/. */
static void assert_no_secret(const char *case_dir) {
    char *out = read_text(g_out);
    assert(out != NULL);
    assert(strstr(out, "SECRET") == NULL);
    free(out);
    char logs[800];
    snprintf(logs, sizeof(logs), "%s/logs", case_dir);
    DIR *d = opendir(logs);
    assert(d != NULL);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char *text = read_text(path_in(logs, e->d_name));
        assert(text != NULL);
        assert(strstr(text, "SECRET") == NULL);
        free(text);
    }
    closedir(d);
}

/* The log of agent `id` exists and holds the fake's stdout and stderr. */
static void assert_log_has_fake_output(const char *case_dir, const char *id) {
    char name[128];
    snprintf(name, sizeof(name), "logs/fleet_%s.log", id);
    char *text = read_text(path_in(case_dir, name));
    assert(text != NULL);
    char want[160];
    snprintf(want, sizeof(want), "fake stdout for %s\n", id);
    assert(strstr(text, want) != NULL);
    snprintf(want, sizeof(want), "fake stderr for %s\n", id);
    assert(strstr(text, want) != NULL);
    free(text);
}

/* Number of lines in `calls` that start with "<id>|". */
static int calls_for(const char *calls, const char *id) {
    int n = 0;
    size_t len = strlen(id);
    for (const char *line = calls; line != NULL && *line != '\0';) {
        if (strncmp(line, id, len) == 0 && line[len] == '|') n++;
        const char *nl = strchr(line, '\n');
        line = nl != NULL ? nl + 1 : NULL;
    }
    return n;
}

/* A minimal experiment log at path: the experiment_log columns the
 * ceiling reads, one row per entry of costs. */
static void make_log_db(const char *path, const double *costs, size_t n) {
    sqlite3 *db = NULL;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    assert(sqlite3_exec(db,
                        "CREATE TABLE experiment_log (id INTEGER PRIMARY KEY, agent_id TEXT NOT NULL, "
                        "status TEXT NOT NULL, total_cost REAL);",
                        NULL, NULL, NULL) == SQLITE_OK);
    for (size_t i = 0; i < n; i++) {
        char sql[160];
        snprintf(sql, sizeof(sql), "INSERT INTO experiment_log (agent_id, status, total_cost) VALUES ('a', 'OK', %.6f);",
                 costs[i]);
        assert(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    }
    sqlite3_close(db);
}

/* Appends one row, as a runner would while the fleet runs. */
static void add_log_row(const char *path, double cost) {
    sqlite3 *db = NULL;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[160];
    snprintf(sql, sizeof(sql), "INSERT INTO experiment_log (agent_id, status, total_cost) VALUES ('a', 'OK', %.6f);",
             cost);
    assert(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}

/* ---- pure functions ------------------------------------------------------------- */

static void test_lookup_password(void) {
    char pw[64];
    const char *acc = "neutral-1:short,neutral-10:ten,retail-01:a:b:c,neutral-10:second,empty:,"
                      "noseparator,demographic-01:x";
    assert(fleet_lookup_password(acc, "neutral-10", pw, sizeof(pw)) == 1 && strcmp(pw, "ten") == 0);
    assert(fleet_lookup_password(acc, "neutral-1", pw, sizeof(pw)) == 1 && strcmp(pw, "short") == 0);
    /* Everything after the first ':' is the password, as in bank_server. */
    assert(fleet_lookup_password(acc, "retail-01", pw, sizeof(pw)) == 1 && strcmp(pw, "a:b:c") == 0);
    assert(fleet_lookup_password(acc, "demographic-01", pw, sizeof(pw)) == 1 && strcmp(pw, "x") == 0);
    /* Not a prefix match, and an empty password counts as missing. */
    assert(fleet_lookup_password(acc, "neutral", pw, sizeof(pw)) == 0 && pw[0] == '\0');
    assert(fleet_lookup_password(acc, "neutral-100", pw, sizeof(pw)) == 0);
    assert(fleet_lookup_password(acc, "empty", pw, sizeof(pw)) == 0);
    assert(fleet_lookup_password(acc, "noseparator", pw, sizeof(pw)) == 0);
    assert(fleet_lookup_password(NULL, "neutral-10", pw, sizeof(pw)) == 0);
    assert(fleet_lookup_password("", "neutral-10", pw, sizeof(pw)) == 0);
    assert(fleet_lookup_password("a:1,", "a", pw, sizeof(pw)) == 1 && strcmp(pw, "1") == 0);
    char tiny[4];
    assert(fleet_lookup_password("a:12345", "a", tiny, sizeof(tiny)) == -1);
    printf("  ok   AGENT_ACCOUNTS lookup\n");
}

static void test_build_interleaved(void) {
    fleet_agent_t *a = NULL;
    size_t n = 0;
    char err[256];
    assert(fleet_build_interleaved("neutral,demographic,retail", 1, 2, &a, &n, err, sizeof(err)) == 0);
    static const char *const want[] = {"neutral-01", "demographic-01", "retail-01",
                                       "neutral-02", "demographic-02", "retail-02"};
    assert(n == 6);
    for (size_t i = 0; i < n; i++) assert(strcmp(a[i].id, want[i]) == 0);
    assert(strcmp(a[1].profile, "demographic") == 0 && strcmp(a[5].profile, "retail") == 0);
    free(a);

    assert(fleet_build_interleaved("retail,neutral", 99, 100, &a, &n, err, sizeof(err)) == 0);
    assert(n == 4);
    assert(strcmp(a[0].id, "retail-99") == 0 && strcmp(a[1].id, "neutral-99") == 0);
    assert(strcmp(a[2].id, "retail-100") == 0 && strcmp(a[3].id, "neutral-100") == 0);
    free(a);

    assert(fleet_build_interleaved("neutral,bogus", 1, 2, &a, &n, err, sizeof(err)) == -1 && a == NULL);
    assert(strstr(err, "bogus") != NULL);
    assert(fleet_build_interleaved("neutral,neutral", 1, 2, &a, &n, err, sizeof(err)) == -1);
    assert(fleet_build_interleaved("neutral,", 1, 2, &a, &n, err, sizeof(err)) == -1);
    assert(fleet_build_interleaved("", 1, 2, &a, &n, err, sizeof(err)) == -1);
    assert(fleet_build_interleaved("neutral", 3, 2, &a, &n, err, sizeof(err)) == -1);
    assert(fleet_build_interleaved("neutral", 0, 2, &a, &n, err, sizeof(err)) == -1);
    printf("  ok   interleaved agent list\n");
}

static void test_parse_agent_list(void) {
    fleet_agent_t *a = NULL;
    size_t n = 0;
    char err[256];
    assert(fleet_parse_agent_list("retail-07:retail,x_1.b:neutral,neutral-01:demographic", &a, &n, err,
                                  sizeof(err)) == 0);
    assert(n == 3);
    assert(strcmp(a[0].id, "retail-07") == 0 && strcmp(a[0].profile, "retail") == 0);
    assert(strcmp(a[1].id, "x_1.b") == 0 && strcmp(a[1].profile, "neutral") == 0);
    assert(strcmp(a[2].id, "neutral-01") == 0 && strcmp(a[2].profile, "demographic") == 0);
    free(a);
    assert(fleet_parse_agent_list("a:neutral,b", &a, &n, err, sizeof(err)) == -1);
    assert(fleet_parse_agent_list("a:neutral,b:hedgefund", &a, &n, err, sizeof(err)) == -1);
    assert(fleet_parse_agent_list("../x:neutral", &a, &n, err, sizeof(err)) == -1);
    assert(fleet_parse_agent_list(".x:neutral", &a, &n, err, sizeof(err)) == -1);
    assert(fleet_parse_agent_list(":neutral", &a, &n, err, sizeof(err)) == -1);
    assert(fleet_parse_agent_list("a:neutral,a:retail", &a, &n, err, sizeof(err)) == -1);
    assert(strstr(err, "twice") != NULL);
    assert(fleet_parse_agent_list("", &a, &n, err, sizeof(err)) == -1);
    printf("  ok   --agents list\n");
}

static int parse_rc(const char *const *args, const char *state_db) {
    int argc = 0;
    while (args[argc] != NULL) argc++;
    fleet_options_t opt;
    char err[512] = "";
    int rc = fleet_parse_args(argc, (char *const *)args, state_db, &opt, err, sizeof(err));
    if (rc == FLEET_PARSE_ERROR) assert(err[0] != '\0');
    fleet_options_free(&opt);
    return rc;
}

static void test_parse_args(void) {
    fleet_options_t opt;
    char err[512];
    {
        const char *args[] = {"fleet_runner", "--days", "242", "--jobs", "20", "--profiles",
                              "neutral,demographic,retail", "--from", "1", "--to", "100", NULL};
        assert(fleet_parse_args(11, (char *const *)args, "/x/y/backtest_state.sqlite", &opt, err, sizeof(err)) ==
               FLEET_PARSE_OK);
        assert(opt.days == 242 && opt.jobs == 20 && opt.stagger_ms == 200);
        assert(strcmp(opt.runner, "./build/backtest_runner") == 0);
        assert(strcmp(opt.log_dir, "/x/y") == 0);
        assert(opt.n_agents == 300);
        assert(strcmp(opt.agents[0].id, "neutral-01") == 0);
        assert(strcmp(opt.agents[1].id, "demographic-01") == 0);
        assert(strcmp(opt.agents[299].id, "retail-100") == 0);
        fleet_options_free(&opt);
    }
    {
        const char *args[] = {"fleet_runner", "--agents=a:neutral", "--days=5", "--runner=/bin/true",
                              "--log-dir", "/tmp/l", "--stagger-ms", "0", NULL};
        assert(fleet_parse_args(8, (char *const *)args, "/ignored/state.sqlite", &opt, err, sizeof(err)) ==
               FLEET_PARSE_OK);
        assert(opt.jobs == 1 && opt.stagger_ms == 0 && opt.n_agents == 1);
        assert(strcmp(opt.runner, "/bin/true") == 0 && strcmp(opt.log_dir, "/tmp/l") == 0);
        fleet_options_free(&opt);
    }
    {
        const char *args[] = {"fleet_runner", "--days", "1", "--agents", "a:neutral", NULL};
        assert(fleet_parse_args(5, (char *const *)args, "state.sqlite", &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(strcmp(opt.log_dir, ".") == 0);
        fleet_options_free(&opt);
        assert(fleet_parse_args(5, (char *const *)args, NULL, &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(strcmp(opt.log_dir, "./data") == 0);
        fleet_options_free(&opt);
        assert(fleet_parse_args(5, (char *const *)args, "", &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(strcmp(opt.log_dir, "./data") == 0);
        fleet_options_free(&opt);
    }

    const char *help[] = {"f", "--days", "1", "--help", NULL};
    assert(parse_rc(help, NULL) == FLEET_PARSE_HELP);
    assert(strstr(k_usage, "--agents") != NULL);

    const char *no_days[] = {"f", "--agents", "a:neutral", NULL};
    const char *no_agents[] = {"f", "--days", "3", NULL};
    const char *both[] = {"f", "--days", "3", "--agents", "a:neutral", "--profiles", "neutral", "--from", "1",
                          "--to", "2", NULL};
    const char *agents_and_from[] = {"f", "--days", "3", "--agents", "a:neutral", "--from", "1", NULL};
    const char *no_to[] = {"f", "--days", "3", "--profiles", "neutral", "--from", "1", NULL};
    const char *no_profiles[] = {"f", "--days", "3", "--from", "1", "--to", "2", NULL};
    const char *bad_range[] = {"f", "--days", "3", "--profiles", "neutral", "--from", "5", "--to", "2", NULL};
    const char *bad_days[] = {"f", "--days", "3x", "--agents", "a:neutral", NULL};
    const char *zero_days[] = {"f", "--days", "0", "--agents", "a:neutral", NULL};
    const char *zero_jobs[] = {"f", "--days", "3", "--jobs", "0", "--agents", "a:neutral", NULL};
    const char *neg_stagger[] = {"f", "--days", "3", "--stagger-ms", "-1", "--agents", "a:neutral", NULL};
    const char *twice[] = {"f", "--days", "3", "--days", "4", "--agents", "a:neutral", NULL};
    const char *unknown[] = {"f", "--days", "3", "--agents", "a:neutral", "--fast", NULL};
    const char *positional[] = {"f", "neutral-01", "--days", "3", NULL};
    const char *dangling[] = {"f", "--agents", "a:neutral", "--days", NULL};
    const char *bad_profile[] = {"f", "--days", "3", "--profiles", "neutral,quant", "--from", "1", "--to", "2", NULL};
    const char *const *bad[] = {no_days,   no_agents, both,        agents_and_from, no_to,   no_profiles,
                                bad_range, bad_days,  zero_days,   zero_jobs,       neg_stagger, twice,
                                unknown,   positional, dangling,   bad_profile};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(parse_rc(bad[i], NULL) == FLEET_PARSE_ERROR);
    }
    printf("  ok   argument parsing and its errors\n");
}

static void test_read_spent_usd(void) {
    const char *dir = new_case("spent");
    double v = -1.0;
    char err[256] = "";

    /* No file yet: 0, and the read must not create it. */
    const char *missing = path_in(dir, "missing.sqlite");
    assert(fleet_read_spent_usd(missing, &v, err, sizeof(err)) == 0 && v == 0.0);
    assert(access(missing, F_OK) != 0);

    /* A database without the table: 0. */
    const char *no_table = path_in(dir, "no_table.sqlite");
    sqlite3 *db = NULL;
    assert(sqlite3_open(no_table, &db) == SQLITE_OK);
    assert(sqlite3_exec(db, "CREATE TABLE other (x INTEGER);", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    v = -1.0;
    assert(fleet_read_spent_usd(no_table, &v, err, sizeof(err)) == 0 && v == 0.0);

    /* Every row counts, NULL costs are skipped, an empty table is 0. */
    const char *log = path_in(dir, "log.sqlite");
    const double costs[] = {0.25, 1.5, 0.0};
    make_log_db(log, costs, 3);
    add_log_row(log, 0.125);
    assert(sqlite3_open(log, &db) == SQLITE_OK);
    assert(sqlite3_exec(db, "INSERT INTO experiment_log (agent_id, status, total_cost) VALUES ('b', 'DRY_RUN', NULL);",
                        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    assert(fleet_read_spent_usd(log, &v, err, sizeof(err)) == 0 && v == 1.875);
    const char *empty = path_in(dir, "empty.sqlite");
    make_log_db(empty, NULL, 0);
    v = -1.0;
    assert(fleet_read_spent_usd(empty, &v, err, sizeof(err)) == 0 && v == 0.0);

    /* Not a database at all: an error, which the supervisor treats as the
     * ceiling being reached. */
    const char *junk = path_in(dir, "junk.sqlite");
    write_text(junk, "this is not an SQLite file, just some text that is long enough to have a header.....\n");
    assert(fleet_read_spent_usd(junk, &v, err, sizeof(err)) == -1 && err[0] != '\0');
    printf("  ok   fleet spend: SUM(total_cost), missing file or table is 0, file never created\n");
}

static void test_parse_max_fleet_cost(void) {
    fleet_options_t opt;
    char err[512];
    setenv("EXPERIMENT_LOG_DB_PATH", "/x/run/experiment_log.sqlite", 1);
    {
        const char *args[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd", "50", NULL};
        assert(fleet_parse_args(7, (char *const *)args, NULL, &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(opt.max_fleet_cost_usd == 50.0);
        assert(strcmp(opt.cost_db_path, "/x/run/experiment_log.sqlite") == 0);
        fleet_options_free(&opt);
    }
    {
        const char *args[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd=0.25", NULL};
        assert(fleet_parse_args(6, (char *const *)args, NULL, &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(opt.max_fleet_cost_usd == 0.25);
        fleet_options_free(&opt);
    }
    {
        /* Without the option: no ceiling, even with EXPERIMENT_LOG_DB_PATH set. */
        const char *args[] = {"f", "--days", "1", "--agents", "a:neutral", NULL};
        assert(fleet_parse_args(5, (char *const *)args, NULL, &opt, err, sizeof(err)) == FLEET_PARSE_OK);
        assert(opt.max_fleet_cost_usd == 0.0 && opt.cost_db_path[0] == '\0');
        fleet_options_free(&opt);
    }

    static const char *const bad_amounts[] = {"abc", "5x", "", "-1", "0", "0.0", "-0", "inf", "nan", "1e999", "1,5"};
    for (size_t i = 0; i < sizeof(bad_amounts) / sizeof(bad_amounts[0]); i++) {
        const char *args[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd", bad_amounts[i], NULL};
        if (parse_rc(args, NULL) != FLEET_PARSE_ERROR) fprintf(stderr, "accepted bad amount '%s'\n", bad_amounts[i]);
        assert(parse_rc(args, NULL) == FLEET_PARSE_ERROR);
    }
    const char *dangling[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd", NULL};
    assert(parse_rc(dangling, NULL) == FLEET_PARSE_ERROR);
    const char *twice[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd", "5",
                           "--max-fleet-cost-usd", "6", NULL};
    assert(parse_rc(twice, NULL) == FLEET_PARSE_ERROR);

    /* The ceiling cannot be enforced without the log it sums. */
    const char *ok_args[] = {"f", "--days", "1", "--agents", "a:neutral", "--max-fleet-cost-usd", "5", NULL};
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    assert(fleet_parse_args(7, (char *const *)ok_args, NULL, &opt, err, sizeof(err)) == FLEET_PARSE_ERROR);
    assert(strstr(err, "EXPERIMENT_LOG_DB_PATH") != NULL);
    fleet_options_free(&opt);
    setenv("EXPERIMENT_LOG_DB_PATH", "", 1);
    assert(parse_rc(ok_args, NULL) == FLEET_PARSE_ERROR);
    unsetenv("EXPERIMENT_LOG_DB_PATH");

    assert(strstr(k_usage, "--max-fleet-cost-usd") != NULL);
    assert(strstr(k_usage, "3 fleet spending ceiling reached") != NULL);
    assert(strstr(k_usage, "overshoot") != NULL);
    /* The new status is distinct from every existing one. */
    assert(FLEET_EXIT_CEILING != FLEET_EXIT_OK && FLEET_EXIT_CEILING != FLEET_EXIT_FAILED &&
           FLEET_EXIT_CEILING != FLEET_EXIT_USAGE && FLEET_EXIT_CEILING != FLEET_EXIT_INTERRUPTED);
    printf("  ok   --max-fleet-cost-usd parsing: bad amounts and missing EXPERIMENT_LOG_DB_PATH rejected\n");
}

/* ---- supervisor, end to end ------------------------------------------------------ */

/* --jobs 1: each agent exactly once, interleaved order, right arguments
 * and password, AGENT_ACCOUNTS hidden from the child, logs per agent. */
static void test_e2e_order_args_password_logs(void) {
    const char *dir = new_case("order");
    unsetenv("FAKE_MODE");
    static const char *const ids[] = {"neutral-01", "demographic-01", "retail-01", "neutral-02", "demographic-02",
                                      "retail-02",  "neutral-03",     "demographic-03", "retail-03"};
    static const char *const profiles[] = {"neutral", "demographic", "retail"};
    char accounts[2048];
    make_accounts(accounts, sizeof(accounts), ids, 9);
    setenv("AGENT_ACCOUNTS", accounts, 1);

    const char *args[] = {"fleet_runner", "--days", "7", "--jobs", "1", "--profiles", "neutral,demographic,retail",
                          "--from", "1", "--to", "3", "--runner", g_fake, "--log-dir", path_in(dir, "logs"),
                          "--stagger-ms", "0", NULL};
    fleet_options_t opt;
    parse_ok(args, &opt);
    fleet_stats_t st;
    int rc = run_supervisor(&opt, accounts, &st);
    assert(rc == FLEET_EXIT_OK);
    assert(st.started == 9 && st.succeeded == 9 && st.failed == 0 && st.max_running == 1 && !st.interrupted);

    char *calls = read_text(path_in(dir, "calls"));
    assert(calls != NULL && count_lines(calls) == 9);
    const char *line = calls;
    for (size_t i = 0; i < 9; i++) {
        char want[128];
        snprintf(want, sizeof(want), "%s|7|%s|3|ok|unset\n", ids[i], profiles[i % 3]);
        assert(strncmp(line, want, strlen(want)) == 0);
        line += strlen(want);
        assert_log_has_fake_output(dir, ids[i]);
    }
    free(calls);

    char *out = read_text(g_out);
    assert(strstr(out, "start neutral-01") != NULL && strstr(out, "end   retail-03") != NULL);
    assert(strstr(out, "done 9 / failed 0 / total 9") != NULL);
    assert(strstr(out, "9 succeeded, 0 failed") != NULL);
    free(out);
    assert_no_secret(dir);
    fleet_options_free(&opt);
    printf("  ok   --jobs 1: interleaved order, arguments, password, logs\n");
}

/* --jobs 3 with 7 agents that overlap: never more than 3 alive. */
static void test_e2e_concurrency_limit(void) {
    const char *dir = new_case("concurrency");
    setenv("FAKE_MODE", "count", 1);
    static const char *const ids[] = {"neutral-01", "retail-01", "neutral-02", "retail-02",
                                      "neutral-03", "retail-03", "neutral-04"};
    char accounts[2048];
    make_accounts(accounts, sizeof(accounts), ids, 7);
    const char *args[] = {"fleet_runner", "--days", "2", "--jobs", "3", "--agents",
                          "neutral-01:neutral,retail-01:retail,neutral-02:neutral,retail-02:retail,"
                          "neutral-03:neutral,retail-03:retail,neutral-04:neutral",
                          "--runner", g_fake, "--log-dir", path_in(dir, "logs"), "--stagger-ms", "0", NULL};
    fleet_options_t opt;
    parse_ok(args, &opt);
    fleet_stats_t st;
    assert(run_supervisor(&opt, accounts, &st) == FLEET_EXIT_OK);
    assert(st.started == 7 && st.succeeded == 7 && st.max_running == 3);

    char *counts = read_text(path_in(dir, "counts"));
    assert(counts != NULL && count_lines(counts) == 7);
    int max_seen = 0;
    for (const char *p = counts; *p != '\0';) {
        int v = atoi(p);
        assert(v >= 1 && v <= 3);
        if (v > max_seen) max_seen = v;
        p = strchr(p, '\n') + 1;
    }
    assert(max_seen == 3); /* the limit was actually reached, so the check means something */
    free(counts);

    char *calls = read_text(path_in(dir, "calls"));
    for (size_t i = 0; i < 7; i++) assert(calls_for(calls, ids[i]) == 1);
    free(calls);
    assert_no_secret(dir);
    unsetenv("FAKE_MODE");
    fleet_options_free(&opt);
    printf("  ok   --jobs 3: never more than 3 children alive\n");
}

/* One child fails, one agent has no password: the rest still run, exit 1. */
static void test_e2e_failure_and_missing_password(void) {
    const char *dir = new_case("failures");
    unsetenv("FAKE_MODE");
    static const char *const with_pw[] = {"neutral-01", "retail-01", "neutral-02", "retail-02"};
    char accounts[2048];
    make_accounts(accounts, sizeof(accounts), with_pw, 4); /* demographic-01 deliberately missing */
    write_text(path_in(dir, "exit_retail-01"), "3\n");
    const char *args[] = {"fleet_runner", "--days", "4", "--jobs", "2", "--agents",
                          "neutral-01:neutral,retail-01:retail,demographic-01:demographic,neutral-02:neutral,"
                          "retail-02:retail",
                          "--runner", g_fake, "--log-dir", path_in(dir, "logs"), "--stagger-ms", "0", NULL};
    fleet_options_t opt;
    parse_ok(args, &opt);
    fleet_stats_t st;
    assert(run_supervisor(&opt, accounts, &st) == FLEET_EXIT_FAILED);
    assert(st.started == 4 && st.succeeded == 3 && st.failed == 2 && st.not_started == 0);

    char *calls = read_text(path_in(dir, "calls"));
    assert(count_lines(calls) == 4);
    assert(calls_for(calls, "demographic-01") == 0);
    for (size_t i = 0; i < 4; i++) assert(calls_for(calls, with_pw[i]) == 1);
    assert(strstr(calls, "|bad|") == NULL);
    free(calls);
    for (size_t i = 0; i < 4; i++) assert_log_has_fake_output(dir, with_pw[i]);
    assert(access(path_in(dir, "logs/fleet_demographic-01.log"), F_OK) != 0); /* no child, no log */

    char *out = read_text(g_out);
    assert(strstr(out, "skip  demographic-01") != NULL);
    assert(strstr(out, "end   retail-01        exit 3") != NULL);
    assert(strstr(out, "3 succeeded, 2 failed") != NULL);
    assert(strstr(out, "failed agents:") != NULL);
    assert(strstr(out, "fleet_retail-01.log") != NULL);
    assert(strstr(out, "run the same fleet command again") != NULL);
    assert(strstr(out, "--agents retail-01:retail\n") != NULL);
    free(out);
    char *log = read_text(path_in(dir, "logs/fleet_retail-01.log"));
    assert(strstr(log, "retail-01 ended: exit 3") != NULL);
    free(log);
    assert_no_secret(dir);
    fleet_options_free(&opt);
    printf("  ok   failing child and missing password: reported, rest run, exit 1\n");
}

/* --stagger-ms spaces out launches even when slots are free. */
static void test_e2e_stagger(void) {
    const char *dir = new_case("stagger");
    unsetenv("FAKE_MODE");
    static const char *const ids[] = {"neutral-01", "neutral-02", "neutral-03"};
    char accounts[512];
    make_accounts(accounts, sizeof(accounts), ids, 3);
    const char *args[] = {"fleet_runner", "--days", "1", "--jobs", "3", "--profiles", "neutral", "--from", "1",
                          "--to", "3", "--runner", g_fake, "--log-dir", path_in(dir, "logs"), "--stagger-ms",
                          "120", NULL};
    fleet_options_t opt;
    parse_ok(args, &opt);
    double t0 = now_s();
    assert(run_supervisor(&opt, accounts, NULL) == FLEET_EXIT_OK);
    assert(now_s() - t0 >= 0.24); /* two gaps of 120 ms */
    char *calls = read_text(path_in(dir, "calls"));
    assert(count_lines(calls) == 3);
    free(calls);
    fleet_options_free(&opt);
    printf("  ok   --stagger-ms\n");
}

static int pid_alive(long pid) { return kill((pid_t)pid, 0) == 0 || errno == EPERM; }

/* SIGTERM to the supervisor: no further launches, each running child's
 * process group gets SIGTERM, exit 130, nothing left running. */
static void test_e2e_sigterm(void) {
    const char *dir = new_case("sigterm");
    setenv("FAKE_MODE", "hang", 1);
    static const char *const ids[] = {"neutral-01", "retail-01", "neutral-02", "retail-02"};
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), ids, 4);
    const char *args[] = {"fleet_runner", "--days", "1", "--jobs", "2", "--profiles", "neutral,retail", "--from",
                          "1", "--to", "2", "--runner", g_fake, "--log-dir", path_in(dir, "logs"), "--stagger-ms",
                          "0", NULL};
    fleet_options_t opt;
    parse_ok(args, &opt);

    fflush(stdout);
    fflush(stderr);
    pid_t sup = fork();
    assert(sup >= 0);
    if (sup == 0) {
        FILE *out = fopen(g_out, "w");
        int rc = out != NULL ? fleet_run(&opt, accounts, out, NULL) : 99;
        if (out != NULL) fclose(out);
        _exit(rc);
    }

    /* Wait until both children have started and spawned their sleep. */
    double deadline = now_s() + 3.0;
    for (;;) {
        char *pids = read_text(path_in(dir, "pids"));
        size_t n = pids != NULL ? count_lines(pids) : 0;
        free(pids);
        if (n >= 4) break;
        assert(now_s() < deadline);
        fleet_sleep_ms(10);
    }
    double t0 = now_s();
    assert(kill(sup, SIGTERM) == 0);
    int status = 0;
    assert(waitpid(sup, &status, 0) == sup);
    assert(now_s() - t0 < 2.0); /* the fakes exit on SIGTERM; no SIGKILL grace needed */
    assert(WIFEXITED(status) && WEXITSTATUS(status) == FLEET_EXIT_INTERRUPTED);

    char *calls = read_text(path_in(dir, "calls"));
    assert(count_lines(calls) == 2); /* nothing launched after the signal */
    assert(calls_for(calls, "neutral-01") == 1 && calls_for(calls, "retail-01") == 1);
    free(calls);
    char *terms = read_text(path_in(dir, "terms"));
    assert(terms != NULL && count_lines(terms) == 2); /* each child got exactly one SIGTERM */
    free(terms);

    /* The runners and the sleeps they started (same process group) are gone. */
    char *pids = read_text(path_in(dir, "pids"));
    deadline = now_s() + 2.0;
    for (const char *p = pids; *p != '\0';) {
        long pid = atol(p);
        while (pid_alive(pid)) {
            assert(now_s() < deadline);
            fleet_sleep_ms(10);
        }
        p = strchr(p, '\n') + 1;
    }
    free(pids);

    char *out = read_text(g_out);
    assert(strstr(out, "interrupted") != NULL);
    assert(strstr(out, "2 not started") != NULL);
    assert(strstr(out, "run the same fleet command again") != NULL);
    free(out);
    assert_no_secret(dir);
    unsetenv("FAKE_MODE");
    fleet_options_free(&opt);
    printf("  ok   SIGTERM: stop launching, terminate children, exit 130, no leftovers\n");
}

/* Parses the four-agent fleet used by the ceiling cases, with the
 * experiment log at log_path and the given ceiling (NULL = no option). */
static void parse_ceiling_fleet(const char *dir, const char *log_path, const char *ceiling, int jobs,
                                fleet_options_t *opt) {
    setenv("EXPERIMENT_LOG_DB_PATH", log_path, 1);
    char jobs_text[8];
    snprintf(jobs_text, sizeof(jobs_text), "%d", jobs);
    const char *args[] = {"fleet_runner", "--days", "1", "--jobs", jobs_text, "--profiles", "neutral,retail",
                          "--from", "1", "--to", "2", "--runner", g_fake, "--log-dir", path_in(dir, "logs"),
                          "--stagger-ms", "0", ceiling != NULL ? "--max-fleet-cost-usd" : NULL, ceiling, NULL};
    parse_ok(args, opt);
}

static const char *const k_ceiling_ids[] = {"neutral-01", "retail-01", "neutral-02", "retail-02"};

/* 1. The run directory has already spent the ceiling (exactly equal
 * counts as reached): nobody starts, the summary says so, exit 3. */
static void test_e2e_ceiling_already_reached(void) {
    const char *dir = new_case("ceiling_before");
    unsetenv("FAKE_MODE");
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), k_ceiling_ids, 4);
    char log[1200];
    snprintf(log, sizeof(log), "%s", path_in(dir, "experiment_log.sqlite"));
    const double costs[] = {3.0, 2.0};
    make_log_db(log, costs, 2);
    fleet_options_t opt;
    parse_ceiling_fleet(dir, log, "5", 2, &opt);
    fleet_stats_t st;
    int rc = run_supervisor(&opt, accounts, &st);
    assert(rc == FLEET_EXIT_CEILING);
    assert(st.started == 0 && st.not_started == 4 && st.stopped_by_ceiling == 0 && st.failed == 0);
    assert(st.ceiling_reached && !st.interrupted);
    assert(access(path_in(dir, "calls"), F_OK) != 0); /* no runner was started */

    char *out = read_text(g_out);
    assert(strstr(out, "spent so far US$5.0000") != NULL);
    assert(strstr(out, "fleet ceiling reached: US$5.0000 spent of the US$5.0000 ceiling") != NULL);
    assert(strstr(out, "0 succeeded, 0 failed, 4 not started, of 4 agents") != NULL);
    assert(strstr(out, "(fleet ceiling reached)") != NULL);
    assert(strstr(out, "4 agents not started and 0 stopped because of the ceiling") != NULL);
    assert(strstr(out, "Rerun the same command with a higher --max-fleet-cost-usd to resume them") != NULL);
    free(out);
    assert_no_secret(dir);
    fleet_options_free(&opt);
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    printf("  ok   fleet ceiling already reached: nothing started, exit %d\n", FLEET_EXIT_CEILING);
}

/* 2. The spend crosses the ceiling while two agents run: each runner
 * logs US$0.60 (1.00 + 0.60 is still under 2.00, so both start; 2.20 is
 * not), both are then stopped (SIGTERM to their groups, nothing left
 * behind), the other two are never started, exit 3. The supervisor runs
 * in this process: the system SQLite on macOS cannot be used in a forked
 * child of a process that already used it, and the real supervisor never
 * does that either (its children exec). */
static void test_e2e_ceiling_crossed_while_running(void) {
    const char *dir = new_case("ceiling_during");
    setenv("FAKE_MODE", "spend", 1);
    setenv("FAKE_SPEND", "0.6", 1);
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), k_ceiling_ids, 4);
    char log[1200];
    snprintf(log, sizeof(log), "%s", path_in(dir, "experiment_log.sqlite"));
    const double costs[] = {1.0};
    make_log_db(log, costs, 1);
    fleet_options_t opt;
    parse_ceiling_fleet(dir, log, "2", 2, &opt);

    double t0 = now_s();
    fleet_stats_t st;
    int rc = run_supervisor(&opt, accounts, &st);
    assert(now_s() - t0 < 2.0); /* stopped within a few checks, well before the fakes' own 5 s */
    assert(rc == FLEET_EXIT_CEILING);
    assert(st.started == 2 && st.stopped_by_ceiling == 2 && st.not_started == 2 && st.failed == 0);
    assert(st.succeeded == 0 && st.ceiling_reached && !st.interrupted);

    char *calls = read_text(path_in(dir, "calls"));
    assert(count_lines(calls) == 2);
    assert(calls_for(calls, "neutral-01") == 1 && calls_for(calls, "retail-01") == 1);
    free(calls);
    char *terms = read_text(path_in(dir, "terms"));
    assert(terms != NULL && count_lines(terms) == 2); /* each running child got one SIGTERM */
    free(terms);
    char *pids = read_text(path_in(dir, "pids"));
    double deadline = now_s() + 2.0;
    for (const char *p = pids; *p != '\0';) {
        long pid = atol(p);
        while (pid_alive(pid)) {
            assert(now_s() < deadline);
            fleet_sleep_ms(10);
        }
        p = strchr(p, '\n') + 1;
    }
    free(pids);

    char *out = read_text(g_out);
    assert(strstr(out, "fleet ceiling reached: US$2.2000 spent of the US$2.0000 ceiling") != NULL);
    assert(strstr(out, "sending SIGTERM to 2 running") != NULL);
    assert(strstr(out, "end   neutral-01       stopped at the fleet ceiling") != NULL);
    assert(strstr(out, "0 succeeded, 0 failed, 2 not started, of 4 agents") != NULL);
    assert(strstr(out, "2 agents not started and 2 stopped because of the ceiling") != NULL);
    assert(strstr(out, "Rerun the same command with a higher --max-fleet-cost-usd to resume them") != NULL);
    assert(strstr(out, "--agents neutral-01:neutral,retail-01:retail,neutral-02:neutral,retail-02:retail\n") != NULL);
    assert(strstr(out, "interrupted") == NULL);
    free(out);
    assert_no_secret(dir);
    unsetenv("FAKE_MODE");
    unsetenv("FAKE_SPEND");
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    fleet_options_free(&opt);
    printf("  ok   fleet ceiling crossed mid-run: running agents stopped, rest not started, exit %d\n",
           FLEET_EXIT_CEILING);
}

/* 3. Spend stays under the ceiling: every agent runs, exit 0. FAKE_MODE
 * count keeps the runners alive long enough for periodic checks too. */
static void test_e2e_ceiling_not_reached(void) {
    const char *dir = new_case("ceiling_under");
    setenv("FAKE_MODE", "count", 1);
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), k_ceiling_ids, 4);
    char log[1200];
    snprintf(log, sizeof(log), "%s", path_in(dir, "experiment_log.sqlite"));
    const double costs[] = {1.0, 0.5};
    make_log_db(log, costs, 2);
    fleet_options_t opt;
    parse_ceiling_fleet(dir, log, "1.5001", 2, &opt);
    fleet_stats_t st;
    assert(run_supervisor(&opt, accounts, &st) == FLEET_EXIT_OK);
    assert(st.started == 4 && st.succeeded == 4 && st.not_started == 0 && !st.ceiling_reached);
    assert(st.spent_usd == 1.5);
    char *calls = read_text(path_in(dir, "calls"));
    for (size_t i = 0; i < 4; i++) assert(calls_for(calls, k_ceiling_ids[i]) == 1);
    free(calls);
    char *out = read_text(g_out);
    assert(strstr(out, "spent so far US$1.5000") != NULL);
    assert(strstr(out, "ceiling reached") == NULL);
    assert(strstr(out, "4 succeeded, 0 failed, 0 not started") != NULL);
    free(out);
    unsetenv("FAKE_MODE");
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    fleet_options_free(&opt);
    printf("  ok   fleet spend under the ceiling: all agents run, exit 0\n");
}

/* 4. No experiment log yet: 0 spent, all agents run, and the supervisor
 * does not create the file. */
static void test_e2e_ceiling_log_missing(void) {
    const char *dir = new_case("ceiling_nolog");
    unsetenv("FAKE_MODE");
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), k_ceiling_ids, 4);
    char log[1200];
    snprintf(log, sizeof(log), "%s", path_in(dir, "not_yet.sqlite"));
    fleet_options_t opt;
    parse_ceiling_fleet(dir, log, "0.01", 1, &opt);
    fleet_stats_t st;
    assert(run_supervisor(&opt, accounts, &st) == FLEET_EXIT_OK);
    assert(st.started == 4 && st.succeeded == 4 && !st.ceiling_reached);
    assert(access(log, F_OK) != 0);
    char *out = read_text(g_out);
    assert(strstr(out, "spent so far US$0.0000") != NULL);
    free(out);
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    fleet_options_free(&opt);
    printf("  ok   fleet ceiling with no experiment log yet: counted as 0, all agents run\n");
}

/* 6. Without the option the log is never consulted: a run directory far
 * over any amount still runs every agent, with the usual output. */
static void test_e2e_no_ceiling_option_unchanged(void) {
    const char *dir = new_case("no_option");
    unsetenv("FAKE_MODE");
    char accounts[1024];
    make_accounts(accounts, sizeof(accounts), k_ceiling_ids, 4);
    char log[1200];
    snprintf(log, sizeof(log), "%s", path_in(dir, "experiment_log.sqlite"));
    const double costs[] = {1000.0};
    make_log_db(log, costs, 1);
    fleet_options_t opt;
    parse_ceiling_fleet(dir, log, NULL, 2, &opt);
    fleet_stats_t st;
    assert(run_supervisor(&opt, accounts, &st) == FLEET_EXIT_OK);
    assert(st.started == 4 && st.succeeded == 4 && !st.ceiling_reached && st.stopped_by_ceiling == 0);
    char *out = read_text(g_out);
    assert(strstr(out, "ceiling") == NULL && strstr(out, "spent") == NULL);
    assert(strstr(out, "4 succeeded, 0 failed, 0 not started, of 4 agents in ") != NULL);
    assert(strstr(out, "run the same fleet command again") == NULL);
    free(out);
    unsetenv("EXPERIMENT_LOG_DB_PATH");
    fleet_options_free(&opt);
    printf("  ok   no --max-fleet-cost-usd: log ignored, output and exit status as before\n");
}

int main(int argc, char **argv) {
    /* Helper mode for the fake runner: add one row to an experiment log. */
    if (argc == 4 && strcmp(argv[1], "add-log-row") == 0) {
        add_log_row(argv[2], atof(argv[3]));
        return 0;
    }
    double t0 = now_s();
    char self[PATH_MAX];
    assert(argc >= 1 && realpath(argv[0], self) != NULL);
    setenv("FAKE_HELPER", self, 1);
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') base = "/tmp";
    size_t blen = strlen(base);
    while (blen > 1 && base[blen - 1] == '/') blen--;
    snprintf(g_root, sizeof(g_root), "%.*s/fleet-runner-test-XXXXXX", (int)blen, base);
    assert(mkdtemp(g_root) != NULL);
    snprintf(g_fake, sizeof(g_fake), "%s/fake_backtest_runner", g_root);
    write_text(g_fake, k_fake_script);
    assert(chmod(g_fake, 0755) == 0);

    test_lookup_password();
    test_build_interleaved();
    test_parse_agent_list();
    test_parse_args();
    test_read_spent_usd();
    test_parse_max_fleet_cost();
    test_e2e_order_args_password_logs();
    test_e2e_concurrency_limit();
    test_e2e_failure_and_missing_password();
    test_e2e_stagger();
    test_e2e_sigterm();
    test_e2e_ceiling_already_reached();
    test_e2e_ceiling_crossed_while_running();
    test_e2e_ceiling_not_reached();
    test_e2e_ceiling_log_missing();
    test_e2e_no_ceiling_option_unchanged();

    rm_tree(g_root);
    printf("test_fleet_runner: ALL TESTS PASSED (%.2f s)\n", now_s() - t0);
    return 0;
}
