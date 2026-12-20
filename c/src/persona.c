/* Nothing below needs more than C17 plus POSIX, but define the feature
 * macros first anyway, like the rest of src/, so the file builds the same
 * with or without the CMake build's forced `-include sys/select.h`. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

/*
 * persona.c -- see persona.h for the contract.
 *
 * Three independent pieces live here:
 *   1. a small CSV reader for the persona table (the exact subset Python's
 *      csv module writes, plus CRLF and a BOM, nothing more);
 *   2. the demographic template renderer (pure, no I/O);
 *   3. the system-prompt composer, the single place where the persona
 *      block is joined to the shared instructions.
 * Every failure carries a specific, human-readable reason, because a
 * misconfigured demographic run must stop at startup with a message that
 * says what to fix, not 242 days later with a generic one.
 */
#include "persona.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define PERSONA_PRINTF_LIKE(fmt_idx, args_idx) __attribute__((format(printf, fmt_idx, args_idx)))
#else
#define PERSONA_PRINTF_LIKE(fmt_idx, args_idx)
#endif

/* ---- small helpers ----------------------------------------------------------- */

static char *dup_n(const char *s, size_t n) {
    char *copy = (char *)malloc(n + 1);
    if (copy == NULL) return NULL;
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

static char *dup_str(const char *s) { return dup_n(s, strlen(s)); }

static void set_error(char **error_out, const char *fmt, ...) PERSONA_PRINTF_LIKE(2, 3);

/* Stores a formatted heap message in *error_out (if the caller wants one).
 * Out-of-memory while formatting leaves *error_out NULL; callers still see
 * the failing return value. */
static void set_error(char **error_out, const char *fmt, ...) {
    if (error_out == NULL) return;
    *error_out = NULL;
    va_list ap;
    va_start(ap, fmt);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) return;
    size_t size = (size_t)needed + 1;
    char *msg = (char *)malloc(size);
    if (msg == NULL) return;
    va_start(ap, fmt);
    vsnprintf(msg, size, fmt, ap);
    va_end(ap);
    *error_out = msg;
}

static void clear_error(char **error_out) {
    if (error_out != NULL) *error_out = NULL;
}

/* ASCII whitespace only. Bytes >= 0x80 (UTF-8 continuation/lead bytes) are
 * never whitespace, so trimming can never cut a multi-byte character. */
static int is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

char *persona_trim_dup(const char *s) {
    if (s == NULL) return NULL;
    const char *start = s;
    const char *end = s + strlen(s);
    while (start < end && is_ascii_space(*start)) start++;
    while (end > start && is_ascii_space(end[-1])) end--;
    return dup_n(start, (size_t)(end - start));
}

/* Growable byte buffer. `failed` latches on the first allocation failure
 * so callers can append freely and check once at the end. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} sbuf_t;

static void sbuf_append(sbuf_t *b, const char *s, size_t n) {
    if (b->failed) return;
    if (b->len + n + 1 > b->cap) {
        size_t new_cap = (b->cap == 0) ? 64 : b->cap;
        while (b->len + n + 1 > new_cap) new_cap *= 2;
        char *grown = (char *)realloc(b->data, new_cap);
        if (grown == NULL) {
            b->failed = 1;
            return;
        }
        b->data = grown;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sbuf_append_char(sbuf_t *b, char c) { sbuf_append(b, &c, 1); }

/* Returns the finished NUL-terminated string (an empty buffer yields "")
 * and hands ownership to the caller, or NULL if any append failed. */
static char *sbuf_finish(sbuf_t *b) {
    if (!b->failed && b->data == NULL) sbuf_append(b, "", 0);
    if (b->failed) {
        free(b->data);
        b->data = NULL;
        return NULL;
    }
    char *out = b->data;
    b->data = NULL;
    b->len = b->cap = 0;
    return out;
}

static void sbuf_free(sbuf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* Reads a whole file. Embedded NUL bytes are rejected: every consumer
 * below treats the contents as a C string, so a NUL would silently cut
 * the text short. `what` names the file's role in error messages. */
static char *read_whole_file(const char *path, const char *what, size_t *len_out, char **error_out) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        set_error(error_out, "cannot read %s \"%s\": %s", what, path, strerror(errno));
        return NULL;
    }
    sbuf_t buf = {NULL, 0, 0, 0};
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        sbuf_append(&buf, chunk, n);
    }
    int read_failed = ferror(f);
    fclose(f);
    if (read_failed) {
        sbuf_free(&buf);
        set_error(error_out, "cannot read %s \"%s\": read error", what, path);
        return NULL;
    }
    size_t len = buf.len;
    char *text = sbuf_finish(&buf);
    if (text == NULL) {
        set_error(error_out, "out of memory reading %s \"%s\"", what, path);
        return NULL;
    }
    if (memchr(text, '\0', len) != NULL) {
        free(text);
        set_error(error_out, "%s \"%s\" contains a NUL byte", what, path);
        return NULL;
    }
    if (len_out != NULL) *len_out = len;
    return text;
}

static char *join_path(const char *dir, const char *filename) {
    size_t dir_len = strlen(dir);
    int needs_slash = (dir_len > 0 && dir[dir_len - 1] != '/');
    size_t total = dir_len + (needs_slash ? 1u : 0u) + strlen(filename) + 1;
    char *out = (char *)malloc(total);
    if (out == NULL) return NULL;
    snprintf(out, total, "%s%s%s", dir, needs_slash ? "/" : "", filename);
    return out;
}

/* ---- persona_row_t ------------------------------------------------------------- */

void persona_row_init(persona_row_t *row) {
    row->count = 0;
    row->names = NULL;
    row->values = NULL;
}

void persona_row_free(persona_row_t *row) {
    if (row == NULL) return;
    for (size_t i = 0; i < row->count; i++) {
        if (row->names != NULL) free(row->names[i]);
        if (row->values != NULL) free(row->values[i]);
    }
    free(row->names);
    free(row->values);
    persona_row_init(row);
}

/* Lookup by a name that is not NUL-terminated (a slice of the template). */
static const char *row_get_n(const persona_row_t *row, const char *name, size_t name_len) {
    if (row == NULL) return NULL;
    for (size_t i = 0; i < row->count; i++) {
        if (strlen(row->names[i]) == name_len && memcmp(row->names[i], name, name_len) == 0) {
            return row->values[i];
        }
    }
    return NULL;
}

const char *persona_row_get(const persona_row_t *row, const char *name) {
    if (name == NULL) return NULL;
    return row_get_n(row, name, strlen(name));
}

/* ---- CSV reader ------------------------------------------------------------------ */

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strvec_t;

static void strvec_free(strvec_t *v) {
    for (size_t i = 0; i < v->count; i++) free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->count = v->cap = 0;
}

/* Takes ownership of `s` (frees it on failure). Returns 0 or -1. */
static int strvec_push(strvec_t *v, char *s) {
    if (s == NULL) return -1;
    if (v->count == v->cap) {
        size_t new_cap = (v->cap == 0) ? 8 : v->cap * 2;
        char **grown = (char **)realloc(v->items, new_cap * sizeof(char *));
        if (grown == NULL) {
            free(s);
            return -1;
        }
        v->items = grown;
        v->cap = new_cap;
    }
    v->items[v->count++] = s;
    return 0;
}

typedef struct {
    const char *p;
    const char *end;
    size_t line; /* 1-based physical line number of *p */
    const char *source;
} csv_cursor_t;

/* True if the cursor is at a line terminator ("\n" or "\r\n"); sets
 * *width to its length. A lone "\r" is not a terminator. */
static int at_line_end(const csv_cursor_t *c, size_t *width) {
    if (c->p >= c->end) return 0;
    if (*c->p == '\n') {
        *width = 1;
        return 1;
    }
    if (*c->p == '\r' && c->p + 1 < c->end && c->p[1] == '\n') {
        *width = 2;
        return 1;
    }
    return 0;
}

/* Reads one record into `fields` (which must be empty). Returns 1 when a
 * record was read, 0 at end of input, -1 on a syntax error (message in
 * *error_out; `fields` may hold partial data the caller must free).
 * Completely empty lines are skipped, as Python's csv.reader does; Python's
 * writer never emits one for a real row (a lone empty field is written as
 * ""). *record_line receives the line the record starts on. */
static int csv_read_record(csv_cursor_t *c, strvec_t *fields, size_t *record_line, char **error_out) {
    size_t w = 0;
    while (at_line_end(c, &w)) {
        c->p += w;
        c->line++;
    }
    if (c->p >= c->end) return 0;
    *record_line = c->line;

    for (;;) {
        sbuf_t field = {NULL, 0, 0, 0};
        int record_done = 0;

        if (c->p < c->end && *c->p == '"') {
            c->p++;
            for (;;) {
                if (c->p >= c->end) {
                    sbuf_free(&field);
                    set_error(error_out, "%s: unterminated quoted field starting on line %zu", c->source,
                              *record_line);
                    return -1;
                }
                char ch = *c->p;
                if (ch == '"') {
                    if (c->p + 1 < c->end && c->p[1] == '"') {
                        sbuf_append_char(&field, '"');
                        c->p += 2;
                        continue;
                    }
                    c->p++; /* closing quote */
                    break;
                }
                if (ch == '\n' || ch == '\r') {
                    sbuf_free(&field);
                    set_error(error_out,
                              "%s: line %zu: line break inside a quoted field (not supported; "
                              "persona values must be single-line)",
                              c->source, c->line);
                    return -1;
                }
                sbuf_append_char(&field, ch);
                c->p++;
            }
            /* After the closing quote only a separator or the end of the
             * record may follow. */
            if (c->p >= c->end) {
                record_done = 1;
            } else if (*c->p == ',') {
                c->p++;
            } else if (at_line_end(c, &w)) {
                c->p += w;
                c->line++;
                record_done = 1;
            } else {
                sbuf_free(&field);
                set_error(error_out, "%s: line %zu: unexpected character after a closing quote", c->source,
                          c->line);
                return -1;
            }
        } else {
            const char *start = c->p;
            while (c->p < c->end && *c->p != ',' && *c->p != '\n' && *c->p != '\r' && *c->p != '"') c->p++;
            sbuf_append(&field, start, (size_t)(c->p - start));
            if (c->p >= c->end) {
                record_done = 1;
            } else if (*c->p == ',') {
                c->p++;
            } else if (at_line_end(c, &w)) {
                c->p += w;
                c->line++;
                record_done = 1;
            } else if (*c->p == '"') {
                sbuf_free(&field);
                set_error(error_out, "%s: line %zu: quote character inside an unquoted field", c->source,
                          c->line);
                return -1;
            } else { /* lone '\r' */
                sbuf_free(&field);
                set_error(error_out, "%s: line %zu: carriage return not followed by a line feed", c->source,
                          c->line);
                return -1;
            }
        }

        char *value = sbuf_finish(&field);
        if (strvec_push(fields, value) != 0) {
            set_error(error_out, "%s: out of memory", c->source);
            return -1;
        }
        if (record_done) return 1;
        /* A trailing comma at end of input still opens one more (empty)
         * field, which the loop reads as an empty unquoted field. */
    }
}

int persona_table_parse_row(const char *csv_text, size_t csv_len, const char *source_name,
                            const char *agent_id, persona_row_t *out, char **error_out) {
    clear_error(error_out);
    persona_row_init(out);
    const char *source = (source_name != NULL) ? source_name : "persona table";
    if (agent_id == NULL || agent_id[0] == '\0') {
        set_error(error_out, "%s: agent_id to look up is empty", source);
        return -1;
    }
    if (csv_text == NULL) {
        set_error(error_out, "%s: no data", source);
        return -1;
    }
    if (memchr(csv_text, '\0', csv_len) != NULL) {
        set_error(error_out, "%s: contains a NUL byte", source);
        return -1;
    }

    csv_cursor_t cur = {csv_text, csv_text + csv_len, 1, source};
    if (csv_len >= 3 && (unsigned char)csv_text[0] == 0xEF && (unsigned char)csv_text[1] == 0xBB &&
        (unsigned char)csv_text[2] == 0xBF) {
        cur.p += 3; /* UTF-8 BOM, e.g. from a spreadsheet re-save */
    }

    strvec_t header = {NULL, 0, 0};
    strvec_t fields = {NULL, 0, 0};
    strvec_t kept = {NULL, 0, 0};
    size_t kept_line = 0;
    size_t header_line = 0;
    int rc = -1;

    int r = csv_read_record(&cur, &header, &header_line, error_out);
    if (r < 0) goto done;
    if (r == 0) {
        set_error(error_out, "%s: empty file (no header line)", source);
        goto done;
    }

    size_t id_col = header.count; /* sentinel: not found */
    for (size_t i = 0; i < header.count; i++) {
        if (header.items[i][0] == '\0') {
            set_error(error_out, "%s: header column %zu has an empty name", source, i + 1);
            goto done;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(header.items[i], header.items[j]) == 0) {
                set_error(error_out, "%s: duplicate column name \"%s\" in header", source, header.items[i]);
                goto done;
            }
        }
        if (strcmp(header.items[i], "agent_id") == 0) id_col = i;
    }
    if (id_col == header.count) {
        set_error(error_out, "%s: header has no agent_id column", source);
        goto done;
    }

    /* Validate every row, not only the one we are looking for: a broken
     * table is broken for every agent, and a duplicate agent_id can only
     * be detected by reading to the end. */
    for (;;) {
        size_t line = 0;
        r = csv_read_record(&cur, &fields, &line, error_out);
        if (r < 0) goto done;
        if (r == 0) break;
        if (fields.count != header.count) {
            set_error(error_out, "%s: line %zu has %zu fields but the header has %zu", source, line,
                      fields.count, header.count);
            goto done;
        }
        if (strcmp(fields.items[id_col], agent_id) == 0) {
            if (kept.items != NULL) {
                set_error(error_out, "%s: agent \"%s\" appears more than once (lines %zu and %zu)", source,
                          agent_id, kept_line, line);
                goto done;
            }
            kept = fields;
            kept_line = line;
            fields.items = NULL;
            fields.count = fields.cap = 0;
        } else {
            strvec_free(&fields);
        }
    }

    if (kept.items == NULL) {
        set_error(error_out, "%s: agent \"%s\" is not in the persona table", source, agent_id);
        goto done;
    }

    out->count = header.count;
    out->names = header.items;
    out->values = kept.items;
    header.items = NULL;
    header.count = header.cap = 0;
    kept.items = NULL;
    kept.count = kept.cap = 0;
    rc = 0;

done:
    strvec_free(&header);
    strvec_free(&fields);
    strvec_free(&kept);
    return rc;
}

int persona_table_load_row(const char *path, const char *agent_id, persona_row_t *out,
                           char **error_out) {
    clear_error(error_out);
    persona_row_init(out);
    size_t len = 0;
    char *text = read_whole_file(path, "persona table", &len, error_out);
    if (text == NULL) return -1;
    int rc = persona_table_parse_row(text, len, path, agent_id, out, error_out);
    free(text);
    return rc;
}

/* ---- demographic template rendering --------------------------------------------- */

static int is_name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }

static int starts_with_2(const char *p, const char *end, char a, char b) {
    return p + 1 < end && p[0] == a && p[1] == b;
}

/* Finds "}}" in [p, end); NULL if absent. */
static const char *find_close(const char *p, const char *end) {
    for (; p + 1 < end; p++) {
        if (p[0] == '}' && p[1] == '}') return p;
    }
    return NULL;
}

/* A value must not be able to change the prompt's structure: no line
 * breaks or other control bytes (it is spliced into one paragraph) and no
 * template braces (it would read as an unrendered placeholder). */
static const char *value_problem(const char *v) {
    if (strstr(v, "{{") != NULL) return "contains \"{{\"";
    if (strstr(v, "}}") != NULL) return "contains \"}}\"";
    for (const unsigned char *u = (const unsigned char *)v; *u != '\0'; u++) {
        if (*u < 0x20 || *u == 0x7F) return "contains a control character (e.g. a line break or tab)";
    }
    return NULL;
}

/* Pass 1 over one trimmed line: validates syntax and values and reports
 * how many placeholders it has and whether all of them have values.
 * Returns 0 or -1 (error set). */
static int scan_line(const char *ls, const char *le, size_t line_no, const persona_row_t *row,
                     size_t *n_placeholders, int *all_present, char **error_out) {
    *n_placeholders = 0;
    *all_present = 1;
    const char *p = ls;
    while (p < le) {
        if (starts_with_2(p, le, '{', '{')) {
            const char *name = p + 2;
            const char *q = name;
            while (q < le && is_name_char(*q)) q++;
            if (!starts_with_2(q, le, '}', '}')) {
                if (find_close(name, le) == NULL) {
                    set_error(error_out, "demographic template line %zu: \"{{\" with no closing \"}}\"", line_no);
                } else {
                    set_error(error_out,
                              "demographic template line %zu: placeholder name must match [a-z0-9_]+",
                              line_no);
                }
                return -1;
            }
            size_t name_len = (size_t)(q - name);
            if (name_len == 0) {
                set_error(error_out, "demographic template line %zu: empty placeholder name \"{{}}\"", line_no);
                return -1;
            }
            (*n_placeholders)++;
            const char *value = row_get_n(row, name, name_len);
            if (value == NULL || value[0] == '\0') {
                *all_present = 0;
            } else {
                const char *problem = value_problem(value);
                if (problem != NULL) {
                    const char *who = persona_row_get(row, "agent_id");
                    set_error(error_out, "persona value \"%.*s\" for agent \"%s\" %s", (int)name_len, name,
                              who != NULL ? who : "?", problem);
                    return -1;
                }
            }
            p = q + 2;
        } else if (starts_with_2(p, le, '}', '}')) {
            set_error(error_out, "demographic template line %zu: stray \"}}\" outside a placeholder", line_no);
            return -1;
        } else {
            p++;
        }
    }
    return 0;
}

/* Pass 2: appends the line with every placeholder replaced. Only called on
 * lines scan_line() accepted with all values present. */
static void emit_line(sbuf_t *out, const char *ls, const char *le, const persona_row_t *row) {
    const char *p = ls;
    const char *text_start = ls;
    while (p < le) {
        if (starts_with_2(p, le, '{', '{')) {
            sbuf_append(out, text_start, (size_t)(p - text_start));
            const char *name = p + 2;
            const char *q = name;
            while (q < le && is_name_char(*q)) q++;
            const char *value = row_get_n(row, name, (size_t)(q - name));
            sbuf_append(out, value, strlen(value));
            p = q + 2;
            text_start = p;
        } else {
            p++;
        }
    }
    sbuf_append(out, text_start, (size_t)(le - text_start));
}

char *persona_render_demographic(const char *template_text, const persona_row_t *row,
                                 char **error_out) {
    clear_error(error_out);
    if (template_text == NULL) {
        set_error(error_out, "demographic template is missing");
        return NULL;
    }
    sbuf_t out = {NULL, 0, 0, 0};
    size_t kept_placeholder_lines = 0;
    size_t line_no = 0;
    const char *p = template_text;
    const char *text_end = template_text + strlen(template_text);

    while (p < text_end) {
        line_no++;
        const char *nl = memchr(p, '\n', (size_t)(text_end - p));
        const char *line_end = (nl != NULL) ? nl : text_end;
        const char *ls = p;
        const char *le = line_end;
        p = (nl != NULL) ? nl + 1 : text_end;

        /* Trimming also strips a CRLF file's '\r'. */
        while (ls < le && is_ascii_space(*ls)) ls++;
        while (le > ls && is_ascii_space(le[-1])) le--;
        if (ls == le) continue;

        size_t n_placeholders = 0;
        int all_present = 1;
        if (scan_line(ls, le, line_no, row, &n_placeholders, &all_present, error_out) != 0) {
            sbuf_free(&out);
            return NULL;
        }
        if (!all_present) continue; /* a variable without data drops its whole sentence */
        if (n_placeholders > 0) kept_placeholder_lines++;

        if (out.len > 0) sbuf_append_char(&out, ' ');
        emit_line(&out, ls, le, row);
    }

    if (kept_placeholder_lines == 0) {
        sbuf_free(&out);
        const char *who = persona_row_get(row, "agent_id");
        set_error(error_out,
                  "demographic persona for agent \"%s\" would contain no background at all (no line with "
                  "placeholders has all of its values)",
                  who != NULL ? who : "?");
        return NULL;
    }
    char *result = sbuf_finish(&out);
    if (result == NULL) set_error(error_out, "out of memory rendering demographic persona");
    return result;
}

/* ---- composition --------------------------------------------------------------------- */

char *persona_compose_system_prompt(const char *persona, const char *base) {
    if (base == NULL) return NULL;
    if (persona == NULL) return dup_str(base);
    sbuf_t out = {NULL, 0, 0, 0};
    sbuf_append(&out, persona, strlen(persona));
    sbuf_append(&out, "\n\n", 2);
    sbuf_append(&out, base, strlen(base));
    return sbuf_finish(&out);
}

/* Reads <dir>/<filename>; `what` labels error messages. */
static char *read_prompt_file(const char *dir, const char *filename, const char *what, char **error_out) {
    char *path = join_path(dir, filename);
    if (path == NULL) {
        set_error(error_out, "out of memory");
        return NULL;
    }
    char *text = read_whole_file(path, what, NULL, error_out);
    free(path);
    return text;
}

static int is_blank(const char *s) {
    for (; *s != '\0'; s++) {
        if (!is_ascii_space(*s)) return 0;
    }
    return 1;
}

/* Builds the demographic persona block for one agent. */
static char *build_demographic_persona(const char *prompts_dir, const char *table_path, const char *agent_id,
                                       char **error_out) {
    char *template_text = read_prompt_file(prompts_dir, "demographic.md", "demographic template", error_out);
    if (template_text == NULL) return NULL;

    persona_row_t row;
    if (persona_table_load_row(table_path, agent_id, &row, error_out) != 0) {
        free(template_text);
        return NULL;
    }
    char *persona = persona_render_demographic(template_text, &row, error_out);
    persona_row_free(&row);
    free(template_text);
    return persona;
}

char *persona_build_system_prompt(const char *prompts_dir, const char *profile,
                                  const char *persona_table_path, const char *agent_id,
                                  char **error_out) {
    clear_error(error_out);
    const char *dir = (prompts_dir != NULL && prompts_dir[0] != '\0') ? prompts_dir : "prompts";
    if (profile == NULL) profile = "";

    /* Check the profile before touching any file, so a typo is reported as
     * a typo rather than as some unrelated missing file. */
    int is_neutral = strcmp(profile, "neutral") == 0;
    int is_retail = strcmp(profile, "retail") == 0;
    int is_demographic = strcmp(profile, "demographic") == 0;
    if (!is_neutral && !is_retail && !is_demographic) {
        set_error(error_out, "unknown prompt profile \"%s\" (expected neutral, retail or demographic)", profile);
        return NULL;
    }

    char *base = read_prompt_file(dir, "system.md", "shared system prompt", error_out);
    if (base == NULL) return NULL;
    if (is_blank(base)) {
        free(base);
        set_error(error_out, "shared system prompt %s/system.md is empty", dir);
        return NULL;
    }

    char *persona = NULL; /* stays NULL for neutral: no persona at all */
    if (is_retail) {
        char *raw = read_prompt_file(dir, "retail.md", "retail persona", error_out);
        if (raw == NULL) {
            free(base);
            return NULL;
        }
        persona = persona_trim_dup(raw);
        free(raw);
        if (persona == NULL) {
            free(base);
            set_error(error_out, "out of memory");
            return NULL;
        }
        if (persona[0] == '\0') {
            /* An empty retail block would quietly turn the upper-bound
             * group into a copy of the baseline. */
            free(persona);
            free(base);
            set_error(error_out, "retail persona %s/retail.md is empty", dir);
            return NULL;
        }
    } else if (is_demographic) {
        const char *table = (persona_table_path != NULL && persona_table_path[0] != '\0')
                                ? persona_table_path
                                : PERSONA_TABLE_DEFAULT_PATH;
        persona = build_demographic_persona(dir, table, agent_id, error_out);
        if (persona == NULL) {
            free(base);
            return NULL;
        }
    }

    char *system_prompt = persona_compose_system_prompt(persona, base);
    free(persona);
    free(base);
    if (system_prompt == NULL) set_error(error_out, "out of memory composing system prompt");
    return system_prompt;
}
