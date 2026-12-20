/* fork/execv, setpgid, kill, sigaction, nanosleep, clock_gettime,
 * localtime_r and setenv/unsetenv are POSIX, not strict C17 -- request
 * them before any system header. macOS hides some declarations unless the
 * full Darwin level is asked for; the macro means nothing on Linux. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

/*
 * fleet_runner: runs many backtest_runner processes, at most J at a time.
 *
 *   fleet_runner --days N [--jobs J] --profiles neutral,demographic,retail --from A --to B
 *   fleet_runner --days N [--jobs J] --agents id1:profile1,id2:profile2,...
 *     [--runner PATH]      default ./build/backtest_runner
 *     [--log-dir DIR]      default: directory of STATE_DB_PATH, else ./data
 *     [--stagger-ms M]     default 200: minimum gap between two launches
 *     [--max-fleet-cost-usd X]  spending ceiling for the whole run directory
 *
 * With --profiles the agents are <profile>-<index>, the index zero-padded
 * to at least two digits (neutral-01 ... neutral-100), launched
 * interleaved by index: neutral-01, demographic-01, retail-01,
 * neutral-02, ... The experiment is paired by index, so a run that is cut
 * short leaves every group equally far along. --agents keeps the order
 * given.
 *
 * This process never talks to the bank or the model. It only starts
 * children, `<runner> <agent_id> <days> <profile>` via fork + execv (no
 * shell), each with:
 *   - the supervisor's environment, plus AGENT_PASSWORD set to that agent's
 *     entry in AGENT_ACCOUNTS ("id1:pw1,id2:pw2"; the password is
 *     everything after the first ':', as bank_server parses it), and
 *     AGENT_ACCOUNTS itself removed, so a runner only ever holds its own
 *     password;
 *   - stdin from /dev/null, stdout and stderr appended to
 *     <log-dir>/fleet_<agent_id>.log (the runner's progress bar never
 *     reaches this terminal);
 *   - its own process group (see "Signals" below).
 * An agent without an AGENT_ACCOUNTS entry is reported and counted as
 * failed; no child is started for it. No password, and nothing from
 * AGENT_ACCOUNTS, is ever printed or written to a log by this program.
 *
 * Exit status: 0 when every agent's child exited 0; 1 when any agent
 * failed (non-zero exit, killed, no password, log not writable); 2 on a
 * usage or setup error before anything was started; 3 when the fleet
 * spending ceiling was reached (see below); 130 after SIGINT, SIGTERM or
 * SIGHUP. 130 wins over 3, and 3 wins over 1.
 *
 * Fleet spending ceiling. MAX_TOTAL_COST_USD limits one agent only (each
 * runner keeps its own budget). --max-fleet-cost-usd X limits the whole
 * fleet: the amount spent is SUM(total_cost) over every row of the
 * experiment_log table in the SQLite file EXPERIMENT_LOG_DB_PATH names,
 * earlier runs in the same file included, so a resumed fleet keeps
 * counting. A missing file or table counts as 0. The file is opened
 * read-only with a busy timeout and never created or written. The amount
 * is read before each agent is started and every FLEET_COST_CHECK_MS
 * while agents run. Once it is >= X (or cannot be read at all), no more
 * agents are started and the running ones are stopped exactly as after
 * an interrupt (SIGTERM to each group, SIGKILL after the grace period);
 * they resume from their checkpoints when the same command is run again
 * with a higher ceiling. Spending can overshoot X by what the running
 * agents spend between two checks, plus calls still in flight when they
 * are stopped. Without the option nothing is read and nothing changes.
 *
 * Signals and process groups. Every child is put in a process group of
 * its own (setpgid in both parent and child, as src/codex_backend.c
 * does). Ctrl-C at the terminal therefore reaches only the supervisor,
 * not the children directly. The supervisor then stops launching, sends
 * SIGTERM to each running child's whole group (the runner and anything it
 * started), waits for them, prints the summary and exits 130. Children
 * that have not exited FLEET_TERM_GRACE_MS after the SIGTERM, or as soon
 * as a second Ctrl-C arrives, get SIGKILL. So each child receives exactly
 * one SIGTERM, from one place, and nothing is left running behind the
 * supervisor. (Children sharing the terminal's group would have received
 * the terminal's SIGINT and then the supervisor's SIGTERM as well.) A
 * SIGHUP that was ignored when the supervisor started (nohup) stays
 * ignored, otherwise it is handled like SIGTERM. Only a SIGKILL of the
 * supervisor itself can leave children behind; they then run to the end
 * of their backtest and are reparented to init.
 *
 * backtest_runner checkpoints every finished day, so the remedy for any
 * failed or interrupted agent is to run the same fleet command again.
 *
 * The pure parts (argument parsing, agent list, AGENT_ACCOUNTS lookup) and
 * the supervisor loop are static functions; tests/test_fleet_runner.c
 * #includes this file with FLEET_RUNNER_NO_MAIN defined to call them.
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FLEET_ID_MAX 64
#define FLEET_PROFILE_MAX 16
#define FLEET_PATH_MAX 1024
#define FLEET_PASSWORD_MAX 512
#define FLEET_MAX_JOBS 256
#define FLEET_MAX_DAYS 100000
#define FLEET_MAX_INDEX 9999
#define FLEET_MAX_STAGGER_MS 600000L
#define FLEET_DEFAULT_STAGGER_MS 200L
#define FLEET_DEFAULT_RUNNER "./build/backtest_runner"
#define FLEET_POLL_MS 20L
#define FLEET_TERM_GRACE_MS 10000L
/* How often the fleet spend is read while agents run. The test defines a
 * shorter period before it includes this file. */
#ifndef FLEET_COST_CHECK_MS
#define FLEET_COST_CHECK_MS 2000L
#endif
#define FLEET_COST_BUSY_TIMEOUT_MS 2000

#define FLEET_EXIT_OK 0
#define FLEET_EXIT_FAILED 1
#define FLEET_EXIT_USAGE 2
#define FLEET_EXIT_CEILING 3
#define FLEET_EXIT_INTERRUPTED 130

#define FLEET_PARSE_OK 0
#define FLEET_PARSE_HELP 1
#define FLEET_PARSE_ERROR (-1)

static const char *const k_fleet_profiles[] = {"neutral", "demographic", "retail"};
#define FLEET_N_PROFILES (sizeof(k_fleet_profiles) / sizeof(k_fleet_profiles[0]))

typedef struct {
    char id[FLEET_ID_MAX];
    char profile[FLEET_PROFILE_MAX];
} fleet_agent_t;

typedef struct {
    int days;
    int jobs;
    long stagger_ms;
    char runner[FLEET_PATH_MAX];
    char log_dir[FLEET_PATH_MAX];
    fleet_agent_t *agents; /* heap, n_agents entries, in launch order */
    size_t n_agents;
    double max_fleet_cost_usd;          /* 0 = no fleet ceiling */
    char cost_db_path[FLEET_PATH_MAX];  /* EXPERIMENT_LOG_DB_PATH, set with the ceiling */
} fleet_options_t;

/* Filled by fleet_run() for the caller (the tests use it). */
typedef struct {
    size_t started;
    size_t succeeded;
    size_t failed;      /* includes agents that were never started for lack of a password */
    size_t not_started; /* left over after an interrupt or the fleet ceiling */
    int max_running;
    int interrupted;
    int ceiling_reached;       /* the fleet ceiling stopped the run */
    size_t stopped_by_ceiling; /* running agents stopped because of it (not counted as failed) */
    double spent_usd;          /* last amount read from the experiment log */
    int spent_unknown;         /* the last read failed */
} fleet_stats_t;

static const char k_usage[] =
    "usage:\n"
    "  fleet_runner --days N [--jobs J] --profiles neutral,demographic,retail --from A --to B [options]\n"
    "  fleet_runner --days N [--jobs J] --agents id1:profile1,id2:profile2,... [options]\n"
    "options:\n"
    "  --days N         simulated trading days per agent (passed to backtest_runner)\n"
    "  --jobs J         at most J backtest_runner processes at once (default 1, max 256)\n"
    "  --profiles LIST  comma-separated subset of neutral, demographic, retail\n"
    "  --from A --to B  agent indices; ids are <profile>-<index>, index padded to 2 digits,\n"
    "                   launched interleaved: <p1>-A, <p2>-A, <p3>-A, <p1>-A+1, ...\n"
    "  --agents LIST    explicit id:profile list, launched in the order given\n"
    "  --runner PATH    backtest_runner executable (default ./build/backtest_runner)\n"
    "  --log-dir DIR    per-agent logs fleet_<id>.log (default: dir of STATE_DB_PATH, else ./data)\n"
    "  --stagger-ms M   minimum gap between two launches (default 200)\n"
    "  --max-fleet-cost-usd X\n"
    "                   spending ceiling in US$ for the whole run directory: SUM(total_cost) of\n"
    "                   experiment_log in EXPERIMENT_LOG_DB_PATH (required), earlier runs included.\n"
    "                   Read before each start and every 2 s; once it is >= X no agent is started\n"
    "                   and running ones are stopped (rerun with a higher X to resume them).\n"
    "                   Spending can overshoot X by what the running agents spend between two\n"
    "                   checks, plus calls still in flight when they are stopped.\n"
    "Each agent's password is taken from AGENT_ACCOUNTS (id:password,...).\n"
    "Exit status: 0 all agents succeeded, 1 some failed, 2 usage/setup error,\n"
    "3 fleet spending ceiling reached, 130 interrupted.\n";

/* ---- small helpers ---------------------------------------------------------- */

#if defined(__GNUC__) || defined(__clang__)
static void set_err(char *err, size_t err_size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#endif

static void set_err(char *err, size_t err_size, const char *fmt, ...) {
    if (err == NULL || err_size == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_size, fmt, ap);
    va_end(ap);
}

static long fleet_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void fleet_sleep_ms(long ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    /* Not restarted on EINTR on purpose: a signal must wake the loop. */
    nanosleep(&ts, NULL);
}

/* Overwrites a buffer that held a password, in a way the compiler keeps. */
static void wipe(char *buf, size_t n) {
    volatile char *p = buf;
    while (n-- > 0) {
        *p++ = '\0';
    }
}

/* Strict decimal parse of the whole string into [lo, hi]. */
static int parse_long_in(const char *s, long lo, long hi, long *out) {
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi) {
        return 0;
    }
    *out = v;
    return 1;
}

/* Strict parse of the whole string as a finite number > 0. */
static int parse_positive_amount(const char *s, double *out) {
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || !isfinite(v) || v <= 0.0) {
        return 0;
    }
    *out = v;
    return 1;
}

static int is_known_profile(const char *p, size_t len) {
    for (size_t i = 0; i < FLEET_N_PROFILES; i++) {
        if (strlen(k_fleet_profiles[i]) == len && strncmp(k_fleet_profiles[i], p, len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Agent ids become part of a file name, so only a safe character set is
 * allowed: letters, digits, '-', '_', '.', not starting with '.'. */
static int is_valid_agent_id(const char *id, size_t len) {
    if (len == 0 || len >= FLEET_ID_MAX || id[0] == '.') {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        char c = id[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                 c == '_' || c == '.';
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

static int has_duplicate_id(const fleet_agent_t *agents, size_t n, const char *id) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(agents[i].id, id) == 0) {
            return 1;
        }
    }
    return 0;
}

static size_t count_items(const char *csv) {
    size_t n = 1;
    for (const char *p = csv; *p != '\0'; p++) {
        if (*p == ',') {
            n++;
        }
    }
    return n;
}

/* ---- agent lists ---------------------------------------------------------------- */

/* Builds <profile>-<index> for every index in [from, to] and every listed
 * profile, interleaved by index. Returns 0 and a heap array, or -1 with a
 * message in err. */
static int fleet_build_interleaved(const char *profiles_csv, long from, long to, fleet_agent_t **out,
                                   size_t *n_out, char *err, size_t err_size) {
    *out = NULL;
    *n_out = 0;
    if (profiles_csv == NULL || profiles_csv[0] == '\0') {
        set_err(err, err_size, "--profiles is empty");
        return -1;
    }
    if (from < 1 || to > FLEET_MAX_INDEX || from > to) {
        set_err(err, err_size, "--from/--to must satisfy 1 <= from <= to <= %d", FLEET_MAX_INDEX);
        return -1;
    }

    const char *profiles[FLEET_N_PROFILES];
    size_t lens[FLEET_N_PROFILES];
    size_t n_profiles = 0;
    const char *p = profiles_csv;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        if (!is_known_profile(p, len)) {
            set_err(err, err_size, "unknown profile '%.*s' in --profiles (expected neutral, demographic, retail)",
                    (int)(len < 40 ? len : 40), p);
            return -1;
        }
        for (size_t i = 0; i < n_profiles; i++) {
            if (lens[i] == len && strncmp(profiles[i], p, len) == 0) {
                set_err(err, err_size, "profile '%.*s' is listed twice in --profiles", (int)len, p);
                return -1;
            }
        }
        profiles[n_profiles] = p;
        lens[n_profiles] = len;
        n_profiles++;
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }

    size_t n = (size_t)(to - from + 1) * n_profiles;
    fleet_agent_t *agents = (fleet_agent_t *)calloc(n, sizeof(fleet_agent_t));
    if (agents == NULL) {
        set_err(err, err_size, "out of memory");
        return -1;
    }
    size_t k = 0;
    for (long idx = from; idx <= to; idx++) {
        for (size_t j = 0; j < n_profiles; j++) {
            snprintf(agents[k].profile, sizeof(agents[k].profile), "%.*s", (int)lens[j], profiles[j]);
            snprintf(agents[k].id, sizeof(agents[k].id), "%s-%02ld", agents[k].profile, idx);
            k++;
        }
    }
    *out = agents;
    *n_out = n;
    return 0;
}

/* Parses "id1:profile1,id2:profile2,...". Order is kept. Returns 0 and a
 * heap array, or -1 with a message in err. */
static int fleet_parse_agent_list(const char *csv, fleet_agent_t **out, size_t *n_out, char *err,
                                  size_t err_size) {
    *out = NULL;
    *n_out = 0;
    if (csv == NULL || csv[0] == '\0') {
        set_err(err, err_size, "--agents is empty");
        return -1;
    }
    size_t cap = count_items(csv);
    fleet_agent_t *agents = (fleet_agent_t *)calloc(cap, sizeof(fleet_agent_t));
    if (agents == NULL) {
        set_err(err, err_size, "out of memory");
        return -1;
    }
    size_t n = 0;
    const char *p = csv;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        const char *colon = memchr(p, ':', len);
        int shown = (int)(len < 60 ? len : 60);
        if (colon == NULL) {
            set_err(err, err_size, "--agents entry '%.*s' is not id:profile", shown, p);
            free(agents);
            return -1;
        }
        size_t id_len = (size_t)(colon - p);
        size_t prof_len = len - id_len - 1;
        if (!is_valid_agent_id(p, id_len)) {
            set_err(err, err_size,
                    "--agents entry '%.*s': agent id must be 1-%d characters of A-Z a-z 0-9 - _ . "
                    "and not start with '.'",
                    shown, p, FLEET_ID_MAX - 1);
            free(agents);
            return -1;
        }
        if (!is_known_profile(colon + 1, prof_len)) {
            set_err(err, err_size, "--agents entry '%.*s': profile must be neutral, demographic or retail", shown,
                    p);
            free(agents);
            return -1;
        }
        snprintf(agents[n].id, sizeof(agents[n].id), "%.*s", (int)id_len, p);
        snprintf(agents[n].profile, sizeof(agents[n].profile), "%.*s", (int)prof_len, colon + 1);
        if (has_duplicate_id(agents, n, agents[n].id)) {
            set_err(err, err_size, "agent '%s' is listed twice in --agents", agents[n].id);
            free(agents);
            return -1;
        }
        n++;
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }
    *out = agents;
    *n_out = n;
    return 0;
}

/* Looks agent_id up in AGENT_ACCOUNTS ("id1:pw1,id2:pw2"). The password
 * is everything after the first ':' up to the next ',', untrimmed, and the
 * first matching entry wins -- the same rules bank_server uses to create
 * the accounts. Returns 1 and the password in out; 0 if there is no entry
 * or its password is empty (backtest_runner would silently fall back to a
 * development password); -1 if the password does not fit in out. Never
 * writes the password anywhere else. */
static int fleet_lookup_password(const char *accounts, const char *agent_id, char *out, size_t out_size) {
    if (out_size > 0) {
        out[0] = '\0';
    }
    if (accounts == NULL || agent_id == NULL || agent_id[0] == '\0') {
        return 0;
    }
    size_t id_len = strlen(agent_id);
    const char *p = accounts;
    for (;;) {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        const char *colon = memchr(p, ':', len);
        if (colon != NULL && (size_t)(colon - p) == id_len && strncmp(p, agent_id, id_len) == 0) {
            size_t pw_len = len - id_len - 1;
            if (pw_len == 0) {
                return 0;
            }
            if (pw_len >= out_size) {
                return -1;
            }
            memcpy(out, colon + 1, pw_len);
            out[pw_len] = '\0';
            return 1;
        }
        if (comma == NULL) {
            return 0;
        }
        p = comma + 1;
    }
}

/* Directory part of a path: "a/b.sqlite" -> "a", "b.sqlite" -> ".", "/b" -> "/". */
static void dir_of(const char *path, char *out, size_t out_size) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        snprintf(out, out_size, ".");
    } else if (slash == path) {
        snprintf(out, out_size, "/");
    } else {
        snprintf(out, out_size, "%.*s", (int)(slash - path), path);
    }
}

/* ---- command line ------------------------------------------------------------------ */

static void fleet_options_free(fleet_options_t *opt) {
    if (opt != NULL) {
        free(opt->agents);
        opt->agents = NULL;
        opt->n_agents = 0;
    }
}

/* Parses argv into opt. state_db_path is STATE_DB_PATH (may be NULL), used
 * only for the default --log-dir. Returns FLEET_PARSE_OK, FLEET_PARSE_HELP
 * (--help given) or FLEET_PARSE_ERROR with a message in err. Accepts both
 * "--opt value" and "--opt=value". */
static int fleet_parse_args(int argc, char *const argv[], const char *state_db_path, fleet_options_t *opt,
                            char *err, size_t err_size) {
    memset(opt, 0, sizeof(*opt));
    const char *v_days = NULL, *v_jobs = NULL, *v_profiles = NULL, *v_from = NULL, *v_to = NULL;
    const char *v_agents = NULL, *v_runner = NULL, *v_log_dir = NULL, *v_stagger = NULL;
    const char *v_max_cost = NULL;

    static const char *const names[] = {"--days",   "--jobs",   "--profiles", "--from",       "--to",
                                        "--agents", "--runner", "--log-dir",  "--stagger-ms", "--max-fleet-cost-usd"};
    const char **slots[] = {&v_days,   &v_jobs,   &v_profiles, &v_from,    &v_to,
                            &v_agents, &v_runner, &v_log_dir,  &v_stagger, &v_max_cost};
    size_t n_names = sizeof(names) / sizeof(names[0]);

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            return FLEET_PARSE_HELP;
        }
        size_t k = 0;
        const char *value = NULL;
        for (; k < n_names; k++) {
            size_t nl = strlen(names[k]);
            if (strcmp(arg, names[k]) == 0) {
                if (i + 1 >= argc) {
                    set_err(err, err_size, "%s needs a value", names[k]);
                    return FLEET_PARSE_ERROR;
                }
                value = argv[++i];
                break;
            }
            if (strncmp(arg, names[k], nl) == 0 && arg[nl] == '=') {
                value = arg + nl + 1;
                break;
            }
        }
        if (k == n_names) {
            set_err(err, err_size, "unknown argument '%.80s'", arg);
            return FLEET_PARSE_ERROR;
        }
        if (*slots[k] != NULL) {
            set_err(err, err_size, "%s given twice", names[k]);
            return FLEET_PARSE_ERROR;
        }
        *slots[k] = value;
    }

    long n = 0;
    if (v_days == NULL) {
        set_err(err, err_size, "--days is required");
        return FLEET_PARSE_ERROR;
    }
    if (!parse_long_in(v_days, 1, FLEET_MAX_DAYS, &n)) {
        set_err(err, err_size, "--days must be an integer from 1 to %d", FLEET_MAX_DAYS);
        return FLEET_PARSE_ERROR;
    }
    opt->days = (int)n;

    opt->jobs = 1;
    if (v_jobs != NULL) {
        if (!parse_long_in(v_jobs, 1, FLEET_MAX_JOBS, &n)) {
            set_err(err, err_size, "--jobs must be an integer from 1 to %d", FLEET_MAX_JOBS);
            return FLEET_PARSE_ERROR;
        }
        opt->jobs = (int)n;
    }

    opt->stagger_ms = FLEET_DEFAULT_STAGGER_MS;
    if (v_stagger != NULL && !parse_long_in(v_stagger, 0, FLEET_MAX_STAGGER_MS, &opt->stagger_ms)) {
        set_err(err, err_size, "--stagger-ms must be an integer from 0 to %ld", FLEET_MAX_STAGGER_MS);
        return FLEET_PARSE_ERROR;
    }

    const char *runner = v_runner != NULL ? v_runner : FLEET_DEFAULT_RUNNER;
    if (runner[0] == '\0' || strlen(runner) >= sizeof(opt->runner)) {
        set_err(err, err_size, "--runner is empty or too long");
        return FLEET_PARSE_ERROR;
    }
    snprintf(opt->runner, sizeof(opt->runner), "%s", runner);

    if (v_log_dir != NULL) {
        if (v_log_dir[0] == '\0' || strlen(v_log_dir) >= sizeof(opt->log_dir) - FLEET_ID_MAX - 16) {
            set_err(err, err_size, "--log-dir is empty or too long");
            return FLEET_PARSE_ERROR;
        }
        snprintf(opt->log_dir, sizeof(opt->log_dir), "%s", v_log_dir);
    } else if (state_db_path != NULL && state_db_path[0] != '\0') {
        if (strlen(state_db_path) >= sizeof(opt->log_dir) - FLEET_ID_MAX - 16) {
            set_err(err, err_size, "STATE_DB_PATH is too long to derive --log-dir from");
            return FLEET_PARSE_ERROR;
        }
        dir_of(state_db_path, opt->log_dir, sizeof(opt->log_dir));
    } else {
        snprintf(opt->log_dir, sizeof(opt->log_dir), "./data");
    }

    /* The ceiling needs the experiment log to be named: without it the
     * spend could not be read, so the ceiling could not be enforced. */
    if (v_max_cost != NULL) {
        if (!parse_positive_amount(v_max_cost, &opt->max_fleet_cost_usd)) {
            set_err(err, err_size, "--max-fleet-cost-usd must be a finite number of US$ greater than 0, not '%.40s'",
                    v_max_cost);
            return FLEET_PARSE_ERROR;
        }
        const char *log_db = getenv("EXPERIMENT_LOG_DB_PATH");
        if (log_db == NULL || log_db[0] == '\0') {
            set_err(err, err_size,
                    "--max-fleet-cost-usd needs EXPERIMENT_LOG_DB_PATH (the experiment log it sums); it is not set");
            return FLEET_PARSE_ERROR;
        }
        if (strlen(log_db) >= sizeof(opt->cost_db_path)) {
            set_err(err, err_size, "EXPERIMENT_LOG_DB_PATH is too long");
            return FLEET_PARSE_ERROR;
        }
        snprintf(opt->cost_db_path, sizeof(opt->cost_db_path), "%s", log_db);
    }

    int by_range = v_profiles != NULL || v_from != NULL || v_to != NULL;
    if (v_agents != NULL && by_range) {
        set_err(err, err_size, "--agents cannot be combined with --profiles/--from/--to");
        return FLEET_PARSE_ERROR;
    }
    if (v_agents == NULL && !by_range) {
        set_err(err, err_size, "give either --profiles with --from and --to, or --agents");
        return FLEET_PARSE_ERROR;
    }
    if (v_agents != NULL) {
        if (fleet_parse_agent_list(v_agents, &opt->agents, &opt->n_agents, err, err_size) != 0) {
            return FLEET_PARSE_ERROR;
        }
        return FLEET_PARSE_OK;
    }
    if (v_profiles == NULL || v_from == NULL || v_to == NULL) {
        set_err(err, err_size, "--profiles, --from and --to must be given together");
        return FLEET_PARSE_ERROR;
    }
    long from = 0, to = 0;
    if (!parse_long_in(v_from, 1, FLEET_MAX_INDEX, &from) || !parse_long_in(v_to, 1, FLEET_MAX_INDEX, &to)) {
        set_err(err, err_size, "--from and --to must be integers from 1 to %d", FLEET_MAX_INDEX);
        return FLEET_PARSE_ERROR;
    }
    if (fleet_build_interleaved(v_profiles, from, to, &opt->agents, &opt->n_agents, err, err_size) != 0) {
        return FLEET_PARSE_ERROR;
    }
    return FLEET_PARSE_OK;
}

/* ---- supervisor ------------------------------------------------------------------- */

typedef enum {
    AGENT_PENDING = 0,
    AGENT_RUNNING,
    AGENT_SUCCEEDED,
    AGENT_FAILED_EXIT,    /* exited non-zero; code = exit status */
    AGENT_FAILED_SIGNAL,  /* killed; code = signal number */
    AGENT_FAILED_NO_PASSWORD,
    AGENT_FAILED_LOCAL,   /* log not writable, fork failed, ... */
    AGENT_STOPPED_CEILING /* stopped by the fleet ceiling; resumes on the next run */
} agent_state_t;

typedef struct {
    agent_state_t state;
    int stop_requested_by_ceiling; /* was running when the ceiling stopped the fleet */
    int code;
    long started_ms;
    long seconds;
} agent_outcome_t;

typedef struct {
    pid_t pid; /* 0 = free slot */
    size_t agent;
} fleet_slot_t;

static volatile sig_atomic_t g_fleet_stop_signals = 0;

static void fleet_on_stop_signal(int sig) {
    (void)sig;
    if (g_fleet_stop_signals < 100) {
        g_fleet_stop_signals = g_fleet_stop_signals + 1;
    }
}

static void fleet_log_path(const fleet_options_t *opt, const fleet_agent_t *a, char *out, size_t out_size) {
    snprintf(out, out_size, "%s/fleet_%s.log", opt->log_dir, a->id);
}

/* "HH:MM:SS " wall-clock prefix for progress lines. */
static void clock_prefix(char *buf, size_t size) {
    time_t t = time(NULL);
    struct tm tm;
    if (localtime_r(&t, &tm) == NULL || strftime(buf, size, "%H:%M:%S", &tm) == 0) {
        snprintf(buf, size, "--:--:--");
    }
}

static void fleet_tally(FILE *out, const fleet_stats_t *s, int running, size_t total) {
    fprintf(out, "  [running %d / done %zu / failed %zu / total %zu]\n", running, s->succeeded, s->failed, total);
    fflush(out);
}

/* Appends one supervisor line (never a password) to an agent's log. */
static void append_to_log(const char *path, const char *line) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    size_t left = strlen(line);
    const char *p = line;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        p += w;
        left -= (size_t)w;
    }
    close(fd);
}

/* Starts one child. Returns its pid, or -1 with a reason in err. */
static pid_t fleet_spawn(const fleet_options_t *opt, const fleet_agent_t *a, const char *password,
                         const char *log_path, char *err, size_t err_size) {
    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log_fd < 0) {
        set_err(err, err_size, "cannot open %s: %s", log_path, strerror(errno));
        return -1;
    }
    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd < 0) {
        set_err(err, err_size, "cannot open /dev/null: %s", strerror(errno));
        close(log_fd);
        return -1;
    }

    {
        char stamp[64];
        time_t t = time(NULL);
        struct tm tm;
        if (localtime_r(&t, &tm) == NULL || strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
            snprintf(stamp, sizeof(stamp), "unknown time");
        }
        char header[256];
        snprintf(header, sizeof(header), "\n=== fleet_runner: starting %s (profile %s, %d days) at %s ===\n", a->id,
                 a->profile, opt->days, stamp);
        ssize_t ignored = write(log_fd, header, strlen(header));
        (void)ignored;
    }

    char days_arg[16];
    snprintf(days_arg, sizeof(days_arg), "%d", opt->days);
    /* execv wants char *const[]; the strings are not modified. */
    char *argv[] = {(char *)opt->runner, (char *)a->id, days_arg, (char *)a->profile, NULL};

    pid_t pid = fork();
    if (pid == 0) {
        /* Child. The supervisor is single-threaded, so setenv/unsetenv are
         * safe here even though they are not async-signal-safe. */
        setpgid(0, 0);
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(SIGINT, &dfl, NULL);
        sigaction(SIGTERM, &dfl, NULL);
        sigaction(SIGPIPE, &dfl, NULL);
        sigaction(SIGCHLD, &dfl, NULL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(null_fd, STDIN_FILENO);
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        if (log_fd > STDERR_FILENO) close(log_fd);
        if (null_fd > STDERR_FILENO) close(null_fd);
        setenv("AGENT_PASSWORD", password, 1);
        unsetenv("AGENT_ACCOUNTS");
        execv(opt->runner, argv);
        static const char msg[] = "fleet_runner: execv of the runner failed\n";
        ssize_t ignored = write(STDERR_FILENO, msg, sizeof(msg) - 1);
        (void)ignored;
        _exit(127);
    }
    int fork_errno = errno;
    close(log_fd);
    close(null_fd);
    if (pid < 0) {
        set_err(err, err_size, "fork failed: %s", strerror(fork_errno));
        return -1;
    }
    /* Also from the parent, so a SIGTERM to the group cannot race the
     * child's own setpgid(). EACCES after exec is harmless. */
    setpgid(pid, pid);
    return pid;
}

/* SUM(total_cost) of experiment_log in the SQLite file at path, in US$.
 * A file or table that does not exist yet counts as 0. The file is opened
 * read-only (never created, never written) with a busy timeout, because
 * the runners write to it at the same time. Returns 0, or -1 with a
 * reason in err. */
static int fleet_read_spent_usd(const char *path, double *out, char *err, size_t err_size) {
    *out = 0.0;
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        set_err(err, err_size, "%s", strerror(errno));
        return -1;
    }
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        set_err(err, err_size, "%s", db != NULL ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
        sqlite3_close(db);
        return -1;
    }
    sqlite3_busy_timeout(db, FLEET_COST_BUSY_TIMEOUT_MS);

    int result = -1;
    int has_table = 0;
    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'experiment_log';",
                            -1, &stmt, NULL);
    if (rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        has_table = sqlite3_column_int(stmt, 0) > 0;
        result = 0;
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (result == 0 && has_table) {
        result = -1;
        /* TOTAL() is 0.0 for an empty table and skips NULLs. */
        rc = sqlite3_prepare_v2(db, "SELECT TOTAL(total_cost) FROM experiment_log;", -1, &stmt, NULL);
        if (rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
            *out = sqlite3_column_double(stmt, 0);
            result = 0;
        }
        sqlite3_finalize(stmt);
    }
    if (result != 0) {
        set_err(err, err_size, "%s", sqlite3_errmsg(db));
    }
    sqlite3_close(db);
    return result;
}

/* Reads the fleet's spend into s and compares it with the ceiling.
 * Returns 1, with the reason in why, when the ceiling is reached or the
 * spend cannot be read (an unreadable log must not mean unlimited spend);
 * 0 otherwise. */
static int fleet_ceiling_reached(const fleet_options_t *opt, fleet_stats_t *s, char *why, size_t why_size) {
    char err[256];
    err[0] = '\0';
    double spent = 0.0;
    if (fleet_read_spent_usd(opt->cost_db_path, &spent, err, sizeof(err)) != 0) {
        s->spent_unknown = 1;
        set_err(why, why_size,
                "cannot read the amount spent from %s (%s); treating the fleet ceiling of US$%.4f as reached",
                opt->cost_db_path, err, opt->max_fleet_cost_usd);
        return 1;
    }
    s->spent_unknown = 0;
    s->spent_usd = spent;
    if (spent >= opt->max_fleet_cost_usd) {
        set_err(why, why_size, "fleet ceiling reached: US$%.4f spent of the US$%.4f ceiling (SUM(total_cost) in %s)",
                spent, opt->max_fleet_cost_usd, opt->cost_db_path);
        return 1;
    }
    return 0;
}

static void signal_group(pid_t pid, int sig) {
    if (kill(-pid, sig) != 0 && errno == ESRCH) {
        kill(pid, sig);
    }
}

static void describe_outcome(const agent_outcome_t *o, char *buf, size_t size) {
    switch (o->state) {
    case AGENT_SUCCEEDED:
        snprintf(buf, size, "exit 0");
        break;
    case AGENT_FAILED_EXIT:
        snprintf(buf, size, "exit %d", o->code);
        break;
    case AGENT_FAILED_SIGNAL:
        snprintf(buf, size, "killed by signal %d", o->code);
        break;
    case AGENT_FAILED_NO_PASSWORD:
        snprintf(buf, size, "no usable AGENT_ACCOUNTS entry, not started");
        break;
    case AGENT_FAILED_LOCAL:
        snprintf(buf, size, "could not be started");
        break;
    case AGENT_STOPPED_CEILING:
        snprintf(buf, size, "stopped at the fleet ceiling");
        break;
    default:
        snprintf(buf, size, "not started");
        break;
    }
}

static int is_failure(agent_state_t s) {
    return s == AGENT_FAILED_EXIT || s == AGENT_FAILED_SIGNAL || s == AGENT_FAILED_NO_PASSWORD ||
           s == AGENT_FAILED_LOCAL;
}

static void print_summary(FILE *out, const fleet_options_t *opt, const agent_outcome_t *outcomes,
                          const fleet_stats_t *s, long elapsed_ms) {
    long secs = elapsed_ms / 1000L;
    char clk[16];
    clock_prefix(clk, sizeof(clk));
    fprintf(out, "%s fleet summary: %zu succeeded, %zu failed, %zu not started, of %zu agents in %ldh%02ldm%02lds%s\n",
            clk, s->succeeded, s->failed, s->not_started, opt->n_agents, secs / 3600, (secs / 60) % 60, secs % 60,
            s->interrupted ? " (interrupted)" : s->ceiling_reached ? " (fleet ceiling reached)" : "");
    if (s->ceiling_reached) {
        if (s->spent_unknown) {
            fprintf(out, "fleet ceiling: amount spent unknown (experiment log not readable), ceiling US$%.4f;",
                    opt->max_fleet_cost_usd);
        } else {
            fprintf(out, "fleet ceiling: US$%.4f spent of the US$%.4f ceiling;", s->spent_usd, opt->max_fleet_cost_usd);
        }
        fprintf(out,
                " %zu agents not started and %zu stopped because of the ceiling.\n"
                "Rerun the same command with a higher --max-fleet-cost-usd to resume them.\n",
                s->not_started, s->stopped_by_ceiling);
    }
    if (s->failed > 0) {
        fprintf(out, "failed agents:\n");
        for (size_t i = 0; i < opt->n_agents; i++) {
            if (!is_failure(outcomes[i].state)) {
                continue;
            }
            char what[96];
            describe_outcome(&outcomes[i], what, sizeof(what));
            if (outcomes[i].state == AGENT_FAILED_NO_PASSWORD) {
                fprintf(out, "  %-16s %s\n", opt->agents[i].id, what);
            } else {
                char path[FLEET_PATH_MAX + FLEET_ID_MAX + 16];
                fleet_log_path(opt, &opt->agents[i], path, sizeof(path));
                fprintf(out, "  %-16s %-26s %s\n", opt->agents[i].id, what, path);
            }
        }
    }
    if (s->failed > 0 || s->not_started > 0 || s->stopped_by_ceiling > 0) {
        fprintf(out,
                "backtest_runner checkpoints every finished day: run the same fleet command again to resume.\n"
                "Agents that already finished skip their done days; failed and unstarted agents continue.\n");
        fprintf(out, "To rerun only the agents that did not succeed: --agents ");
        int first = 1;
        for (size_t i = 0; i < opt->n_agents; i++) {
            agent_state_t st = outcomes[i].state;
            if (st == AGENT_SUCCEEDED || st == AGENT_FAILED_NO_PASSWORD) {
                continue;
            }
            fprintf(out, "%s%s:%s", first ? "" : ",", opt->agents[i].id, opt->agents[i].profile);
            first = 0;
        }
        fprintf(out, "%s\n", first ? "(none startable; fix AGENT_ACCOUNTS first)" : "");
    }
    fflush(out);
}

/* Runs every agent in opt, at most opt->jobs at once. accounts is the
 * AGENT_ACCOUNTS string. Progress goes to out. Returns FLEET_EXIT_OK,
 * FLEET_EXIT_FAILED or FLEET_EXIT_INTERRUPTED. Installs its own SIGINT /
 * SIGTERM / SIGHUP handlers and SIGCHLD default for the duration of the
 * call and restores the previous ones before returning. */
static int fleet_run(const fleet_options_t *opt, const char *accounts, FILE *out, fleet_stats_t *stats_out) {
    fleet_stats_t s;
    memset(&s, 0, sizeof(s));
    size_t total = opt->n_agents;
    int jobs = opt->jobs > 0 ? opt->jobs : 1;

    agent_outcome_t *outcomes = (agent_outcome_t *)calloc(total > 0 ? total : 1, sizeof(agent_outcome_t));
    fleet_slot_t *slots = (fleet_slot_t *)calloc((size_t)jobs, sizeof(fleet_slot_t));
    if (outcomes == NULL || slots == NULL) {
        free(outcomes);
        free(slots);
        fprintf(out, "fleet_runner: out of memory\n");
        return FLEET_EXIT_FAILED;
    }

    struct sigaction on_stop, old_int, old_term, old_hup, old_chld, dfl;
    memset(&on_stop, 0, sizeof(on_stop));
    on_stop.sa_handler = fleet_on_stop_signal;
    sigemptyset(&on_stop.sa_mask);
    on_stop.sa_flags = 0; /* no SA_RESTART: a signal must interrupt the sleep */
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    g_fleet_stop_signals = 0;
    sigaction(SIGINT, &on_stop, &old_int);
    sigaction(SIGTERM, &on_stop, &old_term);
    sigaction(SIGHUP, NULL, &old_hup);
    if (old_hup.sa_handler != SIG_IGN) {
        sigaction(SIGHUP, &on_stop, NULL);
    }
    /* waitpid() needs SIGCHLD not to be ignored, whatever we inherited. */
    sigaction(SIGCHLD, &dfl, &old_chld);

    {
        size_t missing = 0;
        char pw[FLEET_PASSWORD_MAX];
        for (size_t i = 0; i < total; i++) {
            if (fleet_lookup_password(accounts, opt->agents[i].id, pw, sizeof(pw)) != 1) {
                missing++;
            }
        }
        wipe(pw, sizeof(pw));
        char clk[16];
        clock_prefix(clk, sizeof(clk));
        fprintf(out, "%s fleet: %zu agents, at most %d at once, %d days each, runner %s, logs in %s\n", clk, total,
                jobs, opt->days, opt->runner, opt->log_dir);
        if (opt->max_fleet_cost_usd > 0.0) {
            double spent = 0.0;
            char err[256];
            if (fleet_read_spent_usd(opt->cost_db_path, &spent, err, sizeof(err)) == 0) {
                fprintf(out, "%s fleet: spending ceiling US$%.4f on SUM(total_cost) in %s; spent so far US$%.4f\n", clk,
                        opt->max_fleet_cost_usd, opt->cost_db_path, spent);
            } else {
                fprintf(out, "%s fleet: spending ceiling US$%.4f on SUM(total_cost) in %s; cannot read it: %s\n", clk,
                        opt->max_fleet_cost_usd, opt->cost_db_path, err);
            }
        }
        if (missing > 0) {
            fprintf(out, "%s fleet: WARNING: %zu agents have no usable AGENT_ACCOUNTS entry; they will be counted "
                         "as failed without being started\n",
                    clk, missing);
        }
        fflush(out);
    }

    long t0 = fleet_now_ms();
    long next_launch_at = t0;
    size_t next = 0;
    int running = 0;
    int stopping = 0;
    int killed = 0;
    long kill_deadline = 0;
    int ceiling_hit = 0; /* set by a spend check; the stop itself happens in step 2 */
    long next_cost_check = t0;
    char ceiling_why[FLEET_PATH_MAX + 512];
    ceiling_why[0] = '\0';

    for (;;) {
        /* 1. Reap finished children. */
        for (int k = 0; k < jobs; k++) {
            if (slots[k].pid == 0) {
                continue;
            }
            int status = 0;
            pid_t r = waitpid(slots[k].pid, &status, WNOHANG);
            if (r == 0 || (r < 0 && errno == EINTR)) {
                continue;
            }
            size_t ai = slots[k].agent;
            agent_outcome_t *o = &outcomes[ai];
            o->seconds = (fleet_now_ms() - o->started_ms) / 1000L;
            if (r < 0) {
                o->state = AGENT_FAILED_LOCAL; /* lost track of the child (ECHILD) */
            } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                o->state = AGENT_SUCCEEDED;
            } else if (WIFEXITED(status)) {
                o->state = AGENT_FAILED_EXIT;
                o->code = WEXITSTATUS(status);
            } else {
                o->state = AGENT_FAILED_SIGNAL;
                o->code = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            }
            if (o->stop_requested_by_ceiling && o->state != AGENT_SUCCEEDED && o->state != AGENT_FAILED_LOCAL) {
                o->state = AGENT_STOPPED_CEILING;
            }
            if (o->state == AGENT_SUCCEEDED) {
                s.succeeded++;
            } else if (o->state == AGENT_STOPPED_CEILING) {
                s.stopped_by_ceiling++;
            } else {
                s.failed++;
            }
            slots[k].pid = 0;
            running--;

            char what[96], clk[16], path[FLEET_PATH_MAX + FLEET_ID_MAX + 16], line[256];
            describe_outcome(o, what, sizeof(what));
            clock_prefix(clk, sizeof(clk));
            fleet_log_path(opt, &opt->agents[ai], path, sizeof(path));
            snprintf(line, sizeof(line), "=== fleet_runner: %s ended: %s after %ld s ===\n", opt->agents[ai].id,
                     what, o->seconds);
            append_to_log(path, line);
            fprintf(out, "%s end   %-16s %s after %ld s", clk, opt->agents[ai].id, what, o->seconds);
            if (o->state != AGENT_SUCCEEDED) {
                fprintf(out, " (log: %s)", path);
            }
            fleet_tally(out, &s, running, total);
        }

        /* 1b. Fleet ceiling, while agents run: not on every loop turn. */
        if (opt->max_fleet_cost_usd > 0.0 && !stopping && !ceiling_hit && running > 0 &&
            fleet_now_ms() >= next_cost_check) {
            ceiling_hit = fleet_ceiling_reached(opt, &s, ceiling_why, sizeof(ceiling_why));
            next_cost_check = fleet_now_ms() + FLEET_COST_CHECK_MS;
        }

        /* 2. Signals, or the fleet ceiling: the first stops launching and
         * sends SIGTERM; a second signal, or the grace period running
         * out, sends SIGKILL. */
        int sigs = (int)g_fleet_stop_signals;
        if ((sigs > 0 || ceiling_hit) && !stopping) {
            stopping = 1;
            kill_deadline = fleet_now_ms() + FLEET_TERM_GRACE_MS;
            char clk[16];
            clock_prefix(clk, sizeof(clk));
            if (sigs > 0) {
                s.interrupted = 1;
                fprintf(out, "%s fleet: interrupted; not launching more agents, sending SIGTERM to %d running "
                             "(again to kill at once)\n",
                        clk, running);
            } else {
                s.ceiling_reached = 1;
                for (int k = 0; k < jobs; k++) {
                    if (slots[k].pid != 0) {
                        outcomes[slots[k].agent].stop_requested_by_ceiling = 1;
                    }
                }
                fprintf(out, "%s fleet: %s; not launching more agents, sending SIGTERM to %d running\n", clk,
                        ceiling_why, running);
            }
            fflush(out);
            for (int k = 0; k < jobs; k++) {
                if (slots[k].pid != 0) {
                    signal_group(slots[k].pid, SIGTERM);
                }
            }
        }
        /* After an interrupt the second signal kills; after the ceiling
         * the first one does. */
        if (stopping && !killed && running > 0 &&
            (sigs > (s.interrupted ? 1 : 0) || fleet_now_ms() >= kill_deadline)) {
            killed = 1;
            char clk[16];
            clock_prefix(clk, sizeof(clk));
            fprintf(out, "%s fleet: sending SIGKILL to %d still running\n", clk, running);
            fflush(out);
            for (int k = 0; k < jobs; k++) {
                if (slots[k].pid != 0) {
                    signal_group(slots[k].pid, SIGKILL);
                }
            }
        }

        /* 3. Launch while there is room and the stagger allows it. */
        while (!stopping && !ceiling_hit && next < total && running < jobs && fleet_now_ms() >= next_launch_at) {
            if (opt->max_fleet_cost_usd > 0.0) {
                ceiling_hit = fleet_ceiling_reached(opt, &s, ceiling_why, sizeof(ceiling_why));
                next_cost_check = fleet_now_ms() + FLEET_COST_CHECK_MS;
                if (ceiling_hit) {
                    break; /* step 2 of the next turn stops the fleet */
                }
            }
            size_t ai = next++;
            const fleet_agent_t *a = &opt->agents[ai];
            agent_outcome_t *o = &outcomes[ai];
            char clk[16];
            clock_prefix(clk, sizeof(clk));

            char pw[FLEET_PASSWORD_MAX];
            int found = fleet_lookup_password(accounts, a->id, pw, sizeof(pw));
            if (found != 1) {
                wipe(pw, sizeof(pw));
                o->state = AGENT_FAILED_NO_PASSWORD;
                s.failed++;
                fprintf(out, "%s skip  %-16s %s; counted as failed", clk, a->id,
                        found < 0 ? "password in AGENT_ACCOUNTS is too long"
                                  : "no AGENT_ACCOUNTS entry (or an empty password)");
                fleet_tally(out, &s, running, total);
                continue;
            }

            char path[FLEET_PATH_MAX + FLEET_ID_MAX + 16];
            fleet_log_path(opt, a, path, sizeof(path));
            char err[FLEET_PATH_MAX + 128];
            err[0] = '\0';
            pid_t pid = fleet_spawn(opt, a, pw, path, err, sizeof(err));
            wipe(pw, sizeof(pw));
            if (pid < 0) {
                o->state = AGENT_FAILED_LOCAL;
                s.failed++;
                fprintf(out, "%s fail  %-16s %s", clk, a->id, err);
                fleet_tally(out, &s, running, total);
                continue;
            }
            int k = 0;
            while (slots[k].pid != 0) {
                k++;
            }
            slots[k].pid = pid;
            slots[k].agent = ai;
            o->state = AGENT_RUNNING;
            o->started_ms = fleet_now_ms();
            running++;
            s.started++;
            if (running > s.max_running) {
                s.max_running = running;
            }
            next_launch_at = o->started_ms + opt->stagger_ms;
            fprintf(out, "%s start %-16s profile %s (pid %ld)", clk, a->id, a->profile, (long)pid);
            fleet_tally(out, &s, running, total);
        }

        if (running == 0 && (stopping || next >= total)) {
            break;
        }
        if (!ceiling_hit || stopping) {
            fleet_sleep_ms(FLEET_POLL_MS);
        }
    }

    s.not_started = total - next;
    print_summary(out, opt, outcomes, &s, fleet_now_ms() - t0);

    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGHUP, &old_hup, NULL);
    sigaction(SIGCHLD, &old_chld, NULL);

    free(outcomes);
    free(slots);
    if (stats_out != NULL) {
        *stats_out = s;
    }
    if (s.interrupted) {
        return FLEET_EXIT_INTERRUPTED;
    }
    if (s.ceiling_reached) {
        return FLEET_EXIT_CEILING;
    }
    return s.failed == 0 && s.not_started == 0 ? FLEET_EXIT_OK : FLEET_EXIT_FAILED;
}

/* Creates dir (one level) if it does not exist yet. */
static int ensure_dir(const char *dir) {
    struct stat st;
    if (stat(dir, &st) == 0) {
        return S_ISDIR(st.st_mode) ? 0 : -1;
    }
    return mkdir(dir, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

#ifndef FLEET_RUNNER_NO_MAIN
int main(int argc, char **argv) {
    fleet_options_t opt;
    char err[512];
    err[0] = '\0';
    int pr = fleet_parse_args(argc, argv, getenv("STATE_DB_PATH"), &opt, err, sizeof(err));
    if (pr == FLEET_PARSE_HELP) {
        fputs(k_usage, stdout);
        return FLEET_EXIT_OK;
    }
    if (pr != FLEET_PARSE_OK) {
        fprintf(stderr, "fleet_runner: %s\n\n%s", err, k_usage);
        fleet_options_free(&opt);
        return FLEET_EXIT_USAGE;
    }
    if (access(opt.runner, X_OK) != 0) {
        fprintf(stderr, "fleet_runner: cannot execute runner %s: %s (build it, or pass --runner)\n", opt.runner,
                strerror(errno));
        fleet_options_free(&opt);
        return FLEET_EXIT_USAGE;
    }
    if (ensure_dir(opt.log_dir) != 0) {
        fprintf(stderr, "fleet_runner: log directory %s is not usable: %s\n", opt.log_dir, strerror(errno));
        fleet_options_free(&opt);
        return FLEET_EXIT_USAGE;
    }
    const char *accounts = getenv("AGENT_ACCOUNTS");
    if (accounts == NULL || accounts[0] == '\0') {
        fprintf(stderr, "fleet_runner: AGENT_ACCOUNTS is not set; every agent needs its password from it\n");
        fleet_options_free(&opt);
        return FLEET_EXIT_USAGE;
    }
    /* A closed stdout pipe (e.g. `| head`) must not kill the supervisor
     * while children are running; children get SIGPIPE back by default. */
    signal(SIGPIPE, SIG_IGN);
    int rc = fleet_run(&opt, accounts, stdout, NULL);
    fleet_options_free(&opt);
    return rc;
}
#endif
