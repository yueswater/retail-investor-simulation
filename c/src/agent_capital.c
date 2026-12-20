/* getenv is C17, but define the feature macros first anyway, like the rest
 * of src/, so the file builds the same with or without the CMake build's
 * forced `-include sys/select.h`. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

/*
 * agent_capital.c -- see agent_capital.h for the contract.
 *
 * The CSV itself is read by persona_table_load_row() (src/persona.c),
 * which already handles quoting, CRLF, a BOM, ragged rows and a duplicate
 * row for the requested agent, and is tested. This file only adds the
 * capital-specific rules: which column, and what counts as an amount.
 */
#include "agent_capital.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "persona.h"

#define CAPITAL_ID_COLUMN "agent_id"
#define CAPITAL_AMOUNT_COLUMN "initial_capital_twd"

static void clear_error(char **error_out) {
    if (error_out != NULL) *error_out = NULL;
}

static void set_error(char **error_out, const char *fmt, ...) {
    if (error_out == NULL) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *msg = NULL;
    if (n >= 0) {
        msg = (char *)malloc((size_t)n + 1);
        if (msg != NULL) vsnprintf(msg, (size_t)n + 1, fmt, ap2);
    }
    va_end(ap2);
    *error_out = msg;
}

/* persona_table_parse_row() reports "agent not found" with the same -1 as
 * every other problem. It only says so after validating the whole table,
 * so that one message means "the table is fine, this id is just absent".
 * It is recognised by comparing against the exact text persona.c
 * produces for this path and id. If persona.c ever rewords it, the
 * comparison stops matching and the case is reported as a plain
 * AGENT_CAPITAL_ERROR, which is the safe direction (bank_server stops
 * instead of skipping an id); tests/test_agent_capital.c pins the
 * classification so such a drift fails a test first. */
static int is_not_found_message(const char *msg, const char *path, const char *agent_id) {
    if (msg == NULL) return 0;
    const char *mid = ": agent \"";
    const char *tail = "\" is not in the persona table";
    size_t lp = strlen(path), lm = strlen(mid), la = strlen(agent_id), lt = strlen(tail);
    if (strlen(msg) != lp + lm + la + lt) return 0;
    const char *p = msg;
    if (memcmp(p, path, lp) != 0) return 0;
    p += lp;
    if (memcmp(p, mid, lm) != 0) return 0;
    p += lm;
    if (memcmp(p, agent_id, la) != 0) return 0;
    p += la;
    return memcmp(p, tail, lt) == 0;
}

/* Parses one initial_capital_twd cell. Plain ASCII digits only: no sign,
 * no spaces, no separators, no decimal point, because the table is
 * machine-written and anything else means it was edited by hand or
 * produced by the wrong script. Leading zeros are harmless and accepted.
 * Returns 0 and the scaled amount, or -1 with a reason. */
static int parse_capital_cell(const char *cell, const char *path, const char *agent_id, int64_t *out_scaled,
                              char **error_out) {
    if (cell[0] == '\0') {
        set_error(error_out, "%s: agent \"%s\" has an empty %s", path, agent_id, CAPITAL_AMOUNT_COLUMN);
        return -1;
    }
    int64_t twd = 0;
    for (const char *p = cell; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            set_error(error_out,
                      "%s: agent \"%s\" has %s \"%s\", which is not a whole number of dollars in plain digits",
                      path, agent_id, CAPITAL_AMOUNT_COLUMN, cell);
            return -1;
        }
        int64_t digit = (int64_t)(*p - '0');
        /* Checked before multiplying, so neither step can overflow. */
        if (twd > (AGENT_CAPITAL_MAX_TWD - digit) / 10) {
            set_error(error_out, "%s: agent \"%s\" has %s \"%s\", larger than the maximum %lld", path, agent_id,
                      CAPITAL_AMOUNT_COLUMN, cell, (long long)AGENT_CAPITAL_MAX_TWD);
            return -1;
        }
        twd = twd * 10 + digit;
    }
    if (twd == 0) {
        set_error(error_out, "%s: agent \"%s\" has %s \"%s\"; it must be at least 1", path, agent_id,
                  CAPITAL_AMOUNT_COLUMN, cell);
        return -1;
    }
    *out_scaled = twd * MONEY_SCALE;
    return 0;
}

/* Reads the whole file. persona.c has the same helper, but it is private
 * there and this is only a byte copy, not a second CSV parser. */
static char *read_table_file(const char *path, size_t *len_out, char **error_out) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        set_error(error_out, "cannot read capital table \"%s\": %s", path, strerror(errno));
        return NULL;
    }
    char *text = NULL;
    size_t len = 0, cap = 0;
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (len + n + 1 > cap) {
            size_t new_cap = (cap == 0) ? 8192 : cap * 2;
            while (new_cap < len + n + 1) new_cap *= 2;
            char *grown = (char *)realloc(text, new_cap);
            if (grown == NULL) {
                free(text);
                fclose(f);
                set_error(error_out, "out of memory reading capital table \"%s\"", path);
                return NULL;
            }
            text = grown;
            cap = new_cap;
        }
        memcpy(text + len, chunk, n);
        len += n;
    }
    int read_failed = ferror(f);
    fclose(f);
    if (read_failed) {
        free(text);
        set_error(error_out, "cannot read capital table \"%s\": read error", path);
        return NULL;
    }
    if (text == NULL) {
        text = (char *)malloc(1);
        if (text == NULL) {
            set_error(error_out, "out of memory reading capital table \"%s\"", path);
            return NULL;
        }
    }
    text[len] = '\0';
    *len_out = len;
    return text;
}

/* Checks that the header has both required columns, independently of
 * which agents the table lists. The CSV reader only exposes a header
 * through a matching row, so the header line is parsed as a two-line
 * table, header then the same line again as data, and looked up by the
 * id "agent_id" (the value the repeated agent_id column necessarily has).
 * Python's csv module writes no newlines inside fields, so the header is
 * exactly the first non-empty line. */
static int check_header(const char *text, size_t len, const char *path, char **error_out) {
    const char *p = text, *end = text + len;
    if (len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }
    while (p < end && (*p == '\r' || *p == '\n')) p++;
    const char *line_end = memchr(p, '\n', (size_t)(end - p));
    if (line_end == NULL) line_end = end;
    size_t line_len = (size_t)(line_end - p);
    if (line_len > 0 && p[line_len - 1] == '\r') line_len--;
    if (line_len == 0) {
        set_error(error_out, "capital table %s: empty file (no header line)", path);
        return -1;
    }

    char *twice = (char *)malloc(2 * line_len + 3);
    if (twice == NULL) {
        set_error(error_out, "out of memory checking capital table \"%s\"", path);
        return -1;
    }
    memcpy(twice, p, line_len);
    twice[line_len] = '\n';
    memcpy(twice + line_len + 1, p, line_len);
    twice[2 * line_len + 1] = '\n';
    twice[2 * line_len + 2] = '\0';

    persona_row_t row;
    char *parse_error = NULL;
    int rc = -1;
    if (persona_table_parse_row(twice, 2 * line_len + 2, path, CAPITAL_ID_COLUMN, &row, &parse_error) != 0) {
        /* "no agent_id column" lands here, with persona.c's wording. */
        set_error(error_out, "capital table %s", parse_error ? parse_error : "header could not be parsed");
    } else if (persona_row_get(&row, CAPITAL_AMOUNT_COLUMN) == NULL) {
        set_error(error_out, "capital table %s: header has no %s column", path, CAPITAL_AMOUNT_COLUMN);
    } else {
        rc = 0;
    }
    free(parse_error);
    persona_row_free(&row);
    free(twice);
    return rc;
}

const char *agent_capital_table_path_from_env(void) {
    const char *v = getenv(AGENT_CAPITAL_TABLE_ENV);
    return (v != NULL && v[0] != '\0') ? v : NULL;
}

agent_capital_status_t agent_capital_lookup(const char *table_path, const char *agent_id, int64_t *out_scaled,
                                            char **error_out) {
    clear_error(error_out);
    if (out_scaled == NULL || agent_id == NULL) {
        set_error(error_out, "agent_capital_lookup: missing argument");
        if (out_scaled != NULL) *out_scaled = 0;
        return AGENT_CAPITAL_ERROR;
    }
    *out_scaled = 0;

    if (table_path == NULL || table_path[0] == '\0') {
        *out_scaled = AGENT_CAPITAL_DEFAULT_SCALED;
        return AGENT_CAPITAL_OK;
    }

    size_t len = 0;
    char *text = read_table_file(table_path, &len, error_out);
    if (text == NULL) return AGENT_CAPITAL_ERROR;

    agent_capital_status_t st = AGENT_CAPITAL_ERROR;
    persona_row_t row;
    persona_row_init(&row);
    char *parse_error = NULL;

    /* Header first, so a table with the wrong columns is rejected even for
     * an id it does not list. Otherwise bank_server would skip every id of
     * a wrongly chosen file with a warning and start with no accounts. */
    if (check_header(text, len, table_path, error_out) != 0) goto done;

    if (persona_table_parse_row(text, len, table_path, agent_id, &row, &parse_error) != 0) {
        if (is_not_found_message(parse_error, table_path, agent_id)) {
            st = AGENT_CAPITAL_NOT_IN_TABLE;
            set_error(error_out, "%s: agent \"%s\" is not in the capital table", table_path, agent_id);
        } else {
            set_error(error_out, "capital table %s", parse_error ? parse_error : "could not be parsed (out of memory)");
        }
        goto done;
    }

    const char *cell = persona_row_get(&row, CAPITAL_AMOUNT_COLUMN);
    if (cell == NULL) {
        /* Unreachable after check_header(); kept so a future change there
         * cannot turn into a NULL dereference. */
        set_error(error_out, "%s: header has no %s column", table_path, CAPITAL_AMOUNT_COLUMN);
    } else if (parse_capital_cell(cell, table_path, agent_id, out_scaled, error_out) == 0) {
        st = AGENT_CAPITAL_OK;
    }

done:
    free(parse_error);
    persona_row_free(&row);
    free(text);
    if (st != AGENT_CAPITAL_OK) *out_scaled = 0;
    return st;
}

char *agent_capital_format_twd(int64_t scaled, char *out, size_t out_size) {
    if (out == NULL || out_size == 0) return out;
    long long whole = (long long)(scaled / MONEY_SCALE);
    /* Work on the magnitude as unsigned so LLONG_MIN cannot overflow. */
    unsigned long long mag = (whole < 0) ? 0ULL - (unsigned long long)whole : (unsigned long long)whole;
    char digits[32];
    int nd = snprintf(digits, sizeof(digits), "%llu", mag);
    char buf[48];
    size_t j = 0;
    if (whole < 0) buf[j++] = '-';
    for (int i = 0; i < nd; i++) {
        if (i > 0 && (nd - i) % 3 == 0) buf[j++] = ',';
        buf[j++] = digits[i];
    }
    buf[j] = '\0';
    snprintf(out, out_size, "%s", buf);
    return out;
}
