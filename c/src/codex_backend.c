/*
 * codex_backend.c
 *
 * Runs one decision through `codex exec` (see codex_backend.h for why this
 * backend exists and how it differs from the API path).
 *
 * Layout of the private work directory created for every call:
 *
 *   <TMPDIR>/codex-decision-XXXXXX/      (mkdtemp, mode 0700)
 *     cwd/                    empty; Codex's working root and the child's cwd
 *     prompt.txt              req->user_prompt, fed to the child on stdin
 *     schema.json             req->schema_json, passed to --output-schema
 *     events.jsonl            child's stdout (the --json event stream)
 *     stderr.txt              child's stderr
 *     last_message.txt        written by Codex via -o (the final answer)
 *
 * The whole directory is removed before codex_backend_run() returns, on
 * every path. Codex is never started inside the repo because the repo
 * holds future prices the agent must not be able to read.
 *
 * The child is started with fork + execvp (no shell), so prompt text can
 * never be interpreted as shell syntax. It becomes the leader of its own
 * process group so a timeout can kill Codex together with anything it
 * spawned.
 */
/* mkdtemp, realpath, setpgid, kill, nanosleep and clock_gettime are POSIX,
 * not strict C17 -- request them before any system header is included.
 * macOS only declares mkdtemp at its full Darwin level, so ask for that
 * too; the macro means nothing on Linux. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include "codex_backend.h"

#include <cjson/cJSON.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Appended to our system prompt. Codex still advertises its tools to the
 * model, so we say plainly that none may be used; the event-stream check
 * below enforces it. */
static const char k_no_tools_paragraph[] =
    "Decide only from the information in this conversation. Do not run commands, read files, "
    "browse, or call any tool.";

/* Codex features that would give the model a way to reach outside the
 * conversation (shell, apps, plugins, memories, browsing, ...). */
static const char *const k_disabled_features[] = {
    "shell_tool",  "unified_exec",         "apps",         "plugins",     "memories",
    "goals",       "image_generation",     "browser_use",  "browser_use_external",
    "computer_use", "tool_suggest",        "skill_search", "sleep_tool",  "code_mode_host",
    "chronicle",
};
#define N_DISABLED_FEATURES (sizeof(k_disabled_features) / sizeof(k_disabled_features[0]))

/* Cap on stderr / error text copied into error_message, so a chatty
 * failure does not flood the experiment log. */
#define ERROR_TAIL_BYTES 300
#define ERROR_TEXT_BYTES 500

/* After SIGTERM, how long Codex gets to exit before SIGKILL. */
#define KILL_GRACE_MS 2000L
#define POLL_INTERVAL_MS 10L

#define WORK_PATH_MAX 1024

/* ---- small helpers --------------------------------------------------------- */

static char *xstrdup(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, s, len + 1);
    return copy;
}

/* printf into a fresh heap string; NULL on allocation failure. */
#if defined(__GNUC__) || defined(__clang__)
static char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif

static char *xasprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        return NULL;
    }
    char *out = (char *)malloc((size_t)needed + 1);
    if (out == NULL) {
        return NULL;
    }
    va_start(ap, fmt);
    vsnprintf(out, (size_t)needed + 1, fmt, ap);
    va_end(ap);
    return out;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* Growable string, used for the TOML encoding. `failed` latches on the
 * first allocation failure so callers check once at the end. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} strbuf_t;

static void sb_append_n(strbuf_t *sb, const char *s, size_t n) {
    if (sb->failed) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t cap = sb->cap == 0 ? 256 : sb->cap;
        while (sb->len + n + 1 > cap) {
            cap *= 2;
        }
        char *grown = (char *)realloc(sb->data, cap);
        if (grown == NULL) {
            sb->failed = 1;
            return;
        }
        sb->data = grown;
        sb->cap = cap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(strbuf_t *sb, const char *s) { sb_append_n(sb, s, strlen(s)); }

/* Takes the buffer's string, or NULL if any append failed. */
static char *sb_take(strbuf_t *sb) {
    if (sb->failed || sb->data == NULL) {
        free(sb->data);
        return sb->failed ? NULL : xstrdup("");
    }
    return sb->data;
}

/* Appends `text` as a TOML basic string ("..."). Codex parses every
 * `-c key=value` value as TOML, and the system prompt is multi-line
 * Markdown with quotes and backslashes; TOML forbids raw newlines and
 * control characters inside a basic string, so they are escaped.
 * Non-ASCII UTF-8 bytes are legal as-is. */
static void sb_append_toml_string(strbuf_t *sb, const char *text) {
    sb_append(sb, "\"");
    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':
            sb_append(sb, "\\\"");
            break;
        case '\\':
            sb_append(sb, "\\\\");
            break;
        case '\n':
            sb_append(sb, "\\n");
            break;
        case '\r':
            sb_append(sb, "\\r");
            break;
        case '\t':
            sb_append(sb, "\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04X", (unsigned)c);
                sb_append(sb, esc);
            } else {
                sb_append_n(sb, (const char *)p, 1);
            }
            break;
        }
    }
    sb_append(sb, "\"");
}

/* "key=<TOML basic string of value>", heap. */
static char *toml_kv(const char *key, const char *value) {
    strbuf_t sb = {0};
    sb_append(&sb, key);
    sb_append(&sb, "=");
    sb_append_toml_string(&sb, value);
    return sb_take(&sb);
}

/* Our system prompt plus the no-tools paragraph, separated by exactly one
 * blank line however the prompt file happens to end. */
static char *build_developer_instructions(const char *system_prompt) {
    if (system_prompt == NULL || system_prompt[0] == '\0') {
        return xstrdup(k_no_tools_paragraph);
    }
    size_t len = strlen(system_prompt);
    const char *sep = "\n\n";
    if (len >= 2 && system_prompt[len - 1] == '\n' && system_prompt[len - 2] == '\n') {
        sep = "";
    } else if (system_prompt[len - 1] == '\n') {
        sep = "\n";
    }
    return xasprintf("%s%s%s", system_prompt, sep, k_no_tools_paragraph);
}

static int write_text_file(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return 0;
    }
    size_t left = strlen(text);
    const char *p = text;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return 0;
        }
        p += n;
        left -= (size_t)n;
    }
    return close(fd) == 0;
}

/* Deletes a directory tree without a shell. Uses lstat so a symlink that
 * Codex might have left behind is removed, never followed. */
static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir != NULL) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            char *child = xasprintf("%s/%s", path, entry->d_name);
            if (child != NULL) {
                remove_tree(child);
                free(child);
            }
        }
        closedir(dir);
    }
    rmdir(path);
}

/* Last few hundred bytes of a text file on one line, for error messages.
 * Starts on a UTF-8 character boundary so the message stays valid text. */
static char *file_tail_one_line(const char *path, size_t max_bytes) {
    char *text = openai_read_text_file(path);
    if (text == NULL) {
        return NULL;
    }
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ')) {
        text[--len] = '\0';
    }
    size_t start = len > max_bytes ? len - max_bytes : 0;
    while (start < len && ((unsigned char)text[start] & 0xC0) == 0x80) {
        start++;
    }
    for (size_t i = start; i < len; i++) {
        if (text[i] == '\n' || text[i] == '\r') {
            text[i] = ' ';
        }
    }
    char *tail = xstrdup(text + start);
    free(text);
    return tail;
}

/* Copies at most max_bytes of s (on a UTF-8 boundary), heap. */
static char *truncated_copy(const char *s, size_t max_bytes) {
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return xstrdup(s);
    }
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) {
        cut--;
    }
    return xasprintf("%.*s...", (int)cut, s);
}

/* ---- work directory ----------------------------------------------------------- */

typedef struct {
    char root[WORK_PATH_MAX];
    char cwd[WORK_PATH_MAX];
    char prompt[WORK_PATH_MAX];
    char schema[WORK_PATH_MAX];
    char events[WORK_PATH_MAX];
    char stderr_path[WORK_PATH_MAX];
    char last_message[WORK_PATH_MAX];
} workdir_t;

static int join_path(char *out, const char *dir, const char *name) {
    int n = snprintf(out, WORK_PATH_MAX, "%s/%s", dir, name);
    return n > 0 && n < WORK_PATH_MAX;
}

/* Creates the private directory tree. On failure nothing is left behind
 * and wd->root is empty. */
static int workdir_create(workdir_t *wd) {
    memset(wd, 0, sizeof(*wd));
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0') {
        base = "/tmp";
    }
    size_t base_len = strlen(base);
    while (base_len > 1 && base[base_len - 1] == '/') {
        base_len--; /* macOS TMPDIR ends in '/' */
    }
    int n = snprintf(wd->root, sizeof(wd->root), "%.*s/codex-decision-XXXXXX", (int)base_len, base);
    if (n <= 0 || n >= (int)sizeof(wd->root) || mkdtemp(wd->root) == NULL) {
        wd->root[0] = '\0';
        return 0;
    }
    if (!join_path(wd->cwd, wd->root, "cwd") || !join_path(wd->prompt, wd->root, "prompt.txt") ||
        !join_path(wd->schema, wd->root, "schema.json") ||
        !join_path(wd->events, wd->root, "events.jsonl") ||
        !join_path(wd->stderr_path, wd->root, "stderr.txt") ||
        !join_path(wd->last_message, wd->root, "last_message.txt") || mkdir(wd->cwd, 0700) != 0) {
        remove_tree(wd->root);
        wd->root[0] = '\0';
        return 0;
    }
    return 1;
}

static void workdir_destroy(workdir_t *wd) {
    if (wd->root[0] != '\0') {
        remove_tree(wd->root);
        wd->root[0] = '\0';
    }
}

/* ---- child process -------------------------------------------------------------- */

/* What the child reports through the close-on-exec pipe when it fails
 * before execvp() replaces it. EOF on the pipe means exec succeeded. */
typedef struct {
    int stage; /* 1 = chdir, 2 = execvp */
    int err;
} child_failure_t;

typedef enum { SPAWN_OK, SPAWN_LOCAL_ERROR, SPAWN_EXEC_FAILED } spawn_result_t;

static spawn_result_t spawn_codex(const char *bin, char *const argv[], const workdir_t *wd,
                                  pid_t *out_pid, child_failure_t *failure) {
    int in_fd = open(wd->prompt, O_RDONLY);
    int out_fd = open(wd->events, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int err_fd = open(wd->stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int report[2] = {-1, -1};
    int pipe_ok = pipe(report) == 0;
    if (pipe_ok) {
        fcntl(report[0], F_SETFD, FD_CLOEXEC);
        fcntl(report[1], F_SETFD, FD_CLOEXEC);
    }
    if (in_fd < 0 || out_fd < 0 || err_fd < 0 || !pipe_ok) {
        if (in_fd >= 0) close(in_fd);
        if (out_fd >= 0) close(out_fd);
        if (err_fd >= 0) close(err_fd);
        if (pipe_ok) {
            close(report[0]);
            close(report[1]);
        }
        return SPAWN_LOCAL_ERROR;
    }

    pid_t pid = fork();
    if (pid == 0) {
        /* Child: only async-signal-safe calls until exec. */
        child_failure_t f;
        setpgid(0, 0);
        dup2(in_fd, STDIN_FILENO);
        dup2(out_fd, STDOUT_FILENO);
        dup2(err_fd, STDERR_FILENO);
        close(in_fd);
        close(out_fd);
        close(err_fd);
        close(report[0]);
        /* Codex must use its own login, never this project's API settings:
         * OPENAI_API_KEY would bill trial runs to the paid key, and
         * OPENAI_BASE_URL here is a full Responses endpoint that Codex
         * would misread as its provider base URL. unsetenv is not on the
         * async-signal-safe list; it is called here because the caller is
         * single-threaded at this point and it only edits the child's own
         * copy of the environment. */
        unsetenv("OPENAI_API_KEY");
        unsetenv("OPENAI_BASE_URL");
        /* Defense in depth next to -C: even Codex's own process cwd is the
         * empty directory, not wherever the backtest was launched. */
        if (chdir(wd->cwd) != 0) {
            f.stage = 1;
            f.err = errno;
        } else {
            execvp(bin, argv);
            f.stage = 2;
            f.err = errno;
        }
        ssize_t ignored = write(report[1], &f, sizeof(f));
        (void)ignored;
        _exit(127);
    }

    close(in_fd);
    close(out_fd);
    close(err_fd);
    close(report[1]);
    if (pid < 0) {
        close(report[0]);
        return SPAWN_LOCAL_ERROR;
    }
    /* Also set the group from the parent, so a timeout kill cannot race
     * the child's own setpgid(). EACCES after exec is harmless. */
    setpgid(pid, pid);
    *out_pid = pid;

    ssize_t got;
    do {
        got = read(report[0], failure, sizeof(*failure));
    } while (got < 0 && errno == EINTR);
    close(report[0]);
    if (got == (ssize_t)sizeof(*failure)) {
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return SPAWN_EXEC_FAILED;
    }
    return SPAWN_OK;
}

/* Polls until the child exits or the deadline passes. Returns 1 when the
 * child exited on its own, 0 when it was killed for running too long,
 * -1 if waitpid failed. On timeout the whole process group gets SIGTERM,
 * then SIGKILL after a short grace period, and the child is reaped. */
static int wait_with_deadline(pid_t pid, long timeout_ms, int *status_out) {
    long deadline = now_ms() + timeout_ms;
    for (;;) {
        pid_t r = waitpid(pid, status_out, WNOHANG);
        if (r == pid) {
            return 1;
        }
        if (r < 0 && errno != EINTR) {
            return -1;
        }
        if (now_ms() >= deadline) {
            break;
        }
        sleep_ms(POLL_INTERVAL_MS);
    }

    kill(-pid, SIGTERM);
    long grace_deadline = now_ms() + KILL_GRACE_MS;
    while (now_ms() < grace_deadline) {
        if (waitpid(pid, status_out, WNOHANG) == pid) {
            kill(-pid, SIGKILL); /* anything Codex spawned that ignored SIGTERM */
            return 0;
        }
        sleep_ms(POLL_INTERVAL_MS);
    }
    kill(-pid, SIGKILL);
    while (waitpid(pid, status_out, 0) < 0 && errno == EINTR) {
    }
    return 0;
}

/* ---- event stream -------------------------------------------------------------- */

typedef struct {
    char *thread_id;
    long input_tokens;
    long output_tokens;
    char *tool_item_type; /* first item type that is not agent_message/reasoning */
    char *error_text;     /* first top-level "error" message (may be a transient notice) */
    char *failure_text;   /* first "turn.failed" message: the turn did not produce an answer */
    int turn_completed;   /* a "turn.completed" event was seen */
} event_summary_t;

static const char *json_string(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static long json_long(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? (long)v->valuedouble : 0;
}

static void note_error(event_summary_t *s, const char *text) {
    if (s->error_text == NULL) {
        s->error_text = truncated_copy(text != NULL ? text : "(no message)", ERROR_TEXT_BYTES);
    }
}

static void summarize_event(event_summary_t *s, const cJSON *ev) {
    const char *type = json_string(ev, "type");
    if (type == NULL) {
        return;
    }
    if (strcmp(type, "thread.started") == 0) {
        const char *id = json_string(ev, "thread_id");
        if (id != NULL && s->thread_id == NULL) {
            s->thread_id = xstrdup(id);
        }
    } else if (strcmp(type, "turn.completed") == 0) {
        s->turn_completed = 1;
        const cJSON *usage = cJSON_GetObjectItemCaseSensitive(ev, "usage");
        if (cJSON_IsObject(usage)) {
            s->input_tokens += json_long(usage, "input_tokens");
            s->output_tokens += json_long(usage, "output_tokens");
        }
    } else if (strncmp(type, "item.", 5) == 0) {
        /* Research-validity guard: the model may only think and answer.
         * Anything else (command, tool, web search, MCP, file change, an
         * item we do not recognise) means it may have looked outside the
         * information set we gave it.
         *
         * "error" items are Codex's own non-fatal warnings, not model
         * actions: codex-cli 0.169 emits one on every run because we pass
         * --disable code_mode_host ("Code Mode is unavailable ..."). A
         * failed tool call still shows up under its own item type, so
         * allowing these does not open a hole. Fatal errors arrive as
         * top-level "error" / "turn.failed" events, handled below. */
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(ev, "item");
        const char *item_type = cJSON_IsObject(item) ? json_string(item, "type") : NULL;
        int allowed = item_type != NULL &&
                      (strcmp(item_type, "agent_message") == 0 || strcmp(item_type, "reasoning") == 0 ||
                       strcmp(item_type, "error") == 0);
        if (!allowed && s->tool_item_type == NULL) {
            s->tool_item_type = truncated_copy(item_type != NULL ? item_type : "(missing)", 64);
        }
    } else if (strcmp(type, "error") == 0) {
        /* A top-level "error" is not necessarily fatal. Codex also uses it
         * for progress notices while it recovers by itself, e.g.
         * "Reconnecting... 2/5 (unexpected status 403 Forbidden ...)" when
         * its WebSocket is refused, after which it falls back to HTTPS and
         * answers normally. Treating those as failures threw away 23% of
         * the decisions in a trial with 12 parallel runs. The message is
         * kept, and whether it mattered is decided at the end: a turn that
         * completed with a final message succeeded. */
        note_error(s, json_string(ev, "message"));
    } else if (strcmp(type, "turn.failed") == 0) {
        const cJSON *err = cJSON_GetObjectItemCaseSensitive(ev, "error");
        const char *text = cJSON_IsObject(err) ? json_string(err, "message") : NULL;
        if (s->failure_text == NULL) {
            s->failure_text = truncated_copy(text != NULL ? text : "(no message)", ERROR_TEXT_BYTES);
        }
    }
}

/* One JSON object per line; lines that do not parse are skipped (they
 * stay in raw_events for the audit log). */
static void summarize_events(event_summary_t *s, const char *events) {
    const char *line = events;
    while (line != NULL && *line != '\0') {
        const char *nl = strchr(line, '\n');
        size_t len = nl != NULL ? (size_t)(nl - line) : strlen(line);
        if (len > 0) {
            cJSON *ev = cJSON_ParseWithLength(line, len);
            if (cJSON_IsObject(ev)) {
                summarize_event(s, ev);
            }
            cJSON_Delete(ev);
        }
        line = nl != NULL ? nl + 1 : NULL;
    }
}

static int is_blank(const char *s) {
    for (; *s != '\0'; s++) {
        if (*s != ' ' && *s != '\n' && *s != '\r' && *s != '\t') {
            return 0;
        }
    }
    return 1;
}

/* ---- the one entry point ------------------------------------------------------------ */

static void fail(codex_result_t *r, openai_call_status_t status, char *message) {
    r->status = status;
    free(r->error_message);
    r->error_message = message != NULL ? message : xstrdup("codex backend failed");
}

/* Adds a stderr tail to a failure message, when there is one. */
static char *with_stderr(char *message, const workdir_t *wd) {
    char *tail = file_tail_one_line(wd->stderr_path, ERROR_TAIL_BYTES);
    if (message == NULL || tail == NULL || tail[0] == '\0') {
        free(tail);
        return message;
    }
    char *combined = xasprintf("%s; stderr: %s", message, tail);
    free(tail);
    if (combined == NULL) {
        return message;
    }
    free(message);
    return combined;
}

codex_result_t codex_backend_run(const openai_client_config_t *cfg, const openai_request_t *req) {
    codex_result_t result;
    memset(&result, 0, sizeof(result));
    result.status = OPENAI_STATUS_LOCAL_ERROR;

    const char *model = cfg->codex_model != NULL ? cfg->codex_model : cfg->model_id;
    const char *effort = cfg->reasoning_effort != NULL ? cfg->reasoning_effort : "low";
    long timeout_ms = 1000L * (cfg->request_timeout_seconds > 0 ? cfg->request_timeout_seconds : 120);
    if (model == NULL || model[0] == '\0' || req->schema_json == NULL) {
        fail(&result, OPENAI_STATUS_LOCAL_ERROR,
             xstrdup("codex backend needs a model name and an output schema"));
        return result;
    }

    /* A relative CODEX_BIN with a slash would break once the child
     * chdir()s into the empty directory, so resolve it first. */
    const char *bin_env = getenv("CODEX_BIN");
    const char *bin_name = (bin_env != NULL && bin_env[0] != '\0') ? bin_env : "codex";
    char *bin = NULL;
    if (strchr(bin_name, '/') != NULL && bin_name[0] != '/') {
        bin = realpath(bin_name, NULL);
    }
    if (bin == NULL) {
        bin = xstrdup(bin_name);
    }

    workdir_t wd;
    char *effort_kv = toml_kv("model_reasoning_effort", effort);
    char *instructions = build_developer_instructions(req->system_prompt);
    char *instructions_kv = instructions != NULL ? toml_kv("developer_instructions", instructions) : NULL;
    free(instructions);
    if (bin == NULL || effort_kv == NULL || instructions_kv == NULL) {
        free(bin);
        free(effort_kv);
        free(instructions_kv);
        fail(&result, OPENAI_STATUS_LOCAL_ERROR, xstrdup("out of memory building codex arguments"));
        return result;
    }
    if (!workdir_create(&wd)) {
        free(bin);
        free(effort_kv);
        free(instructions_kv);
        fail(&result, OPENAI_STATUS_LOCAL_ERROR,
             xasprintf("could not create a private temp directory: %s", strerror(errno)));
        return result;
    }

    char *events = NULL;
    char *decision = NULL;
    event_summary_t summary;
    memset(&summary, 0, sizeof(summary));

    if (!write_text_file(wd.prompt, req->user_prompt != NULL ? req->user_prompt : "") ||
        !write_text_file(wd.schema, req->schema_json)) {
        fail(&result, OPENAI_STATUS_LOCAL_ERROR,
             xasprintf("could not write the prompt or schema file: %s", strerror(errno)));
        goto cleanup;
    }

    {
        /* execvp wants char *const[]; the strings are not modified. */
        char *argv[16 + 2 * N_DISABLED_FEATURES + 16];
        size_t argc = 0;
#define ARG(s) (argv[argc++] = (char *)(s))
        ARG(bin);
        ARG("exec");
        ARG("-m");
        ARG(model);
        ARG("-c");
        ARG(effort_kv);
        ARG("-c");
        ARG("web_search=\"disabled\"");
        ARG("-c");
        ARG(instructions_kv);
        ARG("--ignore-user-config");
        ARG("--ignore-rules");
        for (size_t i = 0; i < N_DISABLED_FEATURES; i++) {
            ARG("--disable");
            ARG(k_disabled_features[i]);
        }
        ARG("--sandbox");
        ARG("read-only");
        ARG("--skip-git-repo-check");
        ARG("--ephemeral");
        ARG("--color");
        ARG("never");
        ARG("-C");
        ARG(wd.cwd);
        ARG("--output-schema");
        ARG(wd.schema);
        ARG("-o");
        ARG(wd.last_message);
        ARG("--json");
        ARG("-"); /* prompt from stdin */
        argv[argc] = NULL;
#undef ARG

        pid_t pid = -1;
        child_failure_t child_failure = {0, 0};
        spawn_result_t spawned = spawn_codex(bin, argv, &wd, &pid, &child_failure);
        if (spawned == SPAWN_LOCAL_ERROR) {
            fail(&result, OPENAI_STATUS_LOCAL_ERROR,
                 xasprintf("could not start codex: %s", strerror(errno)));
            goto cleanup;
        }
        if (spawned == SPAWN_EXEC_FAILED) {
            fail(&result, OPENAI_STATUS_LOCAL_ERROR,
                 child_failure.stage == 1
                     ? xasprintf("could not enter the codex work directory: %s",
                                 strerror(child_failure.err))
                     : xasprintf("could not execute \"%s\" (set CODEX_BIN?): %s", bin,
                                 strerror(child_failure.err)));
            goto cleanup;
        }
        result.attempted = 1;

        int status = 0;
        int waited = wait_with_deadline(pid, timeout_ms, &status);

        events = openai_read_text_file(wd.events);
        if (events != NULL) {
            summarize_events(&summary, events);
        }
        result.thread_id = summary.thread_id;
        summary.thread_id = NULL;
        result.input_tokens = summary.input_tokens;
        result.output_tokens = summary.output_tokens;

        /* Tool use is checked first: it invalidates the run whatever else
         * happened, and the log must say so rather than "timeout". */
        if (summary.tool_item_type != NULL) {
            fail(&result, OPENAI_STATUS_LOCAL_ERROR,
                 xasprintf("codex used a tool (item type \"%s\"); decision discarded because the "
                           "model may have seen information outside the prompt",
                           summary.tool_item_type));
            goto cleanup;
        }
        if (waited == 0) {
            fail(&result, OPENAI_STATUS_TIMEOUT,
                 xasprintf("codex exec did not finish within %ld seconds; killed",
                           timeout_ms / 1000L));
            goto cleanup;
        }
        if (waited < 0) {
            fail(&result, OPENAI_STATUS_LOCAL_ERROR,
                 xasprintf("waiting for codex failed: %s", strerror(errno)));
            goto cleanup;
        }
        if (summary.failure_text != NULL) {
            fail(&result, OPENAI_STATUS_API_ERROR,
                 xasprintf("codex reported a failed turn: %s", summary.failure_text));
            goto cleanup;
        }
        /* An "error" notice is fatal only when the turn never completed.
         * See summarize_event() for why a completed turn overrides it. */
        if (summary.error_text != NULL && !summary.turn_completed) {
            fail(&result, OPENAI_STATUS_API_ERROR,
                 xasprintf("codex reported an error: %s", summary.error_text));
            goto cleanup;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            char *msg = WIFEXITED(status)
                            ? xasprintf("codex exec exited with status %d", WEXITSTATUS(status))
                            : xasprintf("codex exec was killed by signal %d", WTERMSIG(status));
            fail(&result, OPENAI_STATUS_API_ERROR, with_stderr(msg, &wd));
            goto cleanup;
        }
        decision = openai_read_text_file(wd.last_message);
        if (decision == NULL || is_blank(decision)) {
            fail(&result, OPENAI_STATUS_API_ERROR,
                 with_stderr(xstrdup("codex exec finished without a final message"), &wd));
            goto cleanup;
        }
        result.decision_json_text = decision;
        decision = NULL;
        result.status = OPENAI_STATUS_OK;
    }

cleanup:
    result.raw_events = events;
    workdir_destroy(&wd);
    free(decision);
    free(summary.thread_id);
    free(summary.tool_item_type);
    free(summary.error_text);
    free(summary.failure_text);
    free(bin);
    free(effort_kv);
    free(instructions_kv);
    return result;
}
