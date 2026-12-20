/* mkdtemp/setenv are POSIX, not strict C17. _DARWIN_C_SOURCE keeps them
 * visible on macOS without the CMake build's `-include sys/select.h`. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE

/*
 * test_persona.c
 *
 * Offline tests for src/persona.c: the demographic template renderer, the
 * persona-table CSV reader and the system-prompt composer. All temporary
 * files go under $TMPDIR (or /tmp); nothing is written inside the repo.
 *
 * The last group of tests uses the REAL prompts/ files and pins the
 * research-validity invariant: every profile ends with exactly the bytes
 * of prompts/system.md, neutral is exactly that file, and the demographic
 * persona drops precisely the sentence whose variable is unavailable.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "persona.h"

/* ---- assertion helpers (print the strings involved before aborting) ------- */

#define EXPECT_STREQ(actual, expected)                                                            \
    do {                                                                                          \
        const char *_a = (actual), *_e = (expected);                                              \
        if (_a == NULL || strcmp(_a, _e) != 0) {                                                  \
            fprintf(stderr, "%s:%d: expected [%s]\n            got      [%s]\n", __FILE__,        \
                    __LINE__, _e, _a ? _a : "(null)");                                            \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

#define EXPECT_CONTAINS(hay, needle)                                                              \
    do {                                                                                          \
        const char *_h = (hay), *_n = (needle);                                                   \
        if (_h == NULL || strstr(_h, _n) == NULL) {                                               \
            fprintf(stderr, "%s:%d: expected [%s] to contain [%s]\n", __FILE__, __LINE__,         \
                    _h ? _h : "(null)", _n);                                                      \
            abort();                                                                              \
        }                                                                                         \
    } while (0)

static int ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s), lx = strlen(suffix);
    return ls >= lx && memcmp(s + ls - lx, suffix, lx) == 0;
}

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
    snprintf(g_temp_dir, sizeof(g_temp_dir), "%.*s/test_persona_XXXXXX", (int)len, base);
    char *made = mkdtemp(g_temp_dir);
    assert(made != NULL);
}

/* Writes `content` to <temp dir>/<name>; returns the path (owned by the
 * temp-file registry, removed by temp_dir_remove()). Rewriting the same
 * name reuses its registry slot. */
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

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(size >= 0);
    char *buf = (char *)malloc((size_t)size + 1);
    assert(buf != NULL);
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

/* ---- row helpers ----------------------------------------------------------------- */

static char *xdup(const char *s) {
    char *c = (char *)malloc(strlen(s) + 1);
    assert(c != NULL);
    memcpy(c, s, strlen(s) + 1);
    return c;
}

/* Builds a row by hand, for values the CSV reader would refuse (newlines). */
static persona_row_t make_row(const char *const *names, const char *const *values, size_t n) {
    persona_row_t row;
    row.count = n;
    row.names = (char **)malloc(n * sizeof(char *));
    row.values = (char **)malloc(n * sizeof(char *));
    assert(row.names != NULL && row.values != NULL);
    for (size_t i = 0; i < n; i++) {
        row.names[i] = xdup(names[i]);
        row.values[i] = xdup(values[i]);
    }
    return row;
}

static persona_row_t parse_ok(const char *csv, const char *agent_id) {
    persona_row_t row;
    char *err = (char *)"sentinel";
    int rc = persona_table_parse_row(csv, strlen(csv), "test.csv", agent_id, &row, &err);
    if (rc != 0) {
        fprintf(stderr, "unexpected parse error: %s\n", err ? err : "(null)");
        abort();
    }
    assert(err == NULL);
    return row;
}

static void expect_parse_error(const char *csv, size_t len, const char *agent_id, const char *needle) {
    persona_row_t row;
    char *err = NULL;
    int rc = persona_table_parse_row(csv, len, "test.csv", agent_id, &row, &err);
    if (rc == 0) {
        fprintf(stderr, "expected a parse error containing [%s] for csv [%s]\n", needle, csv);
        abort();
    }
    assert(row.count == 0 && row.names == NULL && row.values == NULL);
    EXPECT_CONTAINS(err, needle);
    free(err);
}

static void expect_render_error(const char *tmpl, const persona_row_t *row, const char *needle) {
    char *err = NULL;
    char *out = persona_render_demographic(tmpl, row, &err);
    if (out != NULL) {
        fprintf(stderr, "expected a render error containing [%s], got [%s]\n", needle, out);
        abort();
    }
    EXPECT_CONTAINS(err, needle);
    free(err);
}

static char *render_ok(const char *tmpl, const persona_row_t *row) {
    char *err = (char *)"sentinel";
    char *out = persona_render_demographic(tmpl, row, &err);
    if (out == NULL) {
        fprintf(stderr, "unexpected render error: %s\n", err ? err : "(null)");
        abort();
    }
    assert(err == NULL);
    return out;
}

static const char *const FOUR_NAMES[] = {"agent_id", "age", "education", "household_income", "household_type"};

/* ---- section 2: demographic template rendering ---------------------------------- */

static void test_render_basic_join_and_trim(void) {
    const char *vals[] = {"d-01", "37 years old", "a bachelor's degree", "NT$1,200,000", "a couple"};
    persona_row_t row = make_row(FOUR_NAMES, vals, 5);
    const char *tmpl =
        "  You are {{age}}.  \n"
        "\n"
        "   \t \n"
        "Your education is {{education}}.\n"
        "Income {{household_income}}, household {{household_type}}.\n"
        "Act like this person.";  /* no trailing newline, no placeholder */
    char *out = render_ok(tmpl, &row);
    EXPECT_STREQ(out,
                 "You are 37 years old. Your education is a bachelor's degree. Income NT$1,200,000, "
                 "household a couple. Act like this person.");
    free(out);
    persona_row_free(&row);
}

static void test_render_drops_line_with_any_empty_placeholder(void) {
    const char *vals[] = {"d-01", "37", "", "high", ""};
    persona_row_t row = make_row(FOUR_NAMES, vals, 5);
    const char *tmpl =
        "Age {{age}}.\n"
        "Edu {{education}}.\n"
        "Income {{household_income}} and type {{household_type}}.\n" /* one of two empty: dropped */
        "Fixed line.\n";
    char *out = render_ok(tmpl, &row);
    EXPECT_STREQ(out, "Age 37. Fixed line.");
    free(out);
    persona_row_free(&row);
}

static void test_render_missing_column_counts_as_unavailable(void) {
    const char *names[] = {"agent_id", "age"};
    const char *vals[] = {"d-01", "37"};
    persona_row_t row = make_row(names, vals, 2);
    char *out = render_ok("Age {{age}}.\nRegion {{region}}.\n", &row);
    EXPECT_STREQ(out, "Age 37.");
    free(out);
    persona_row_free(&row);
}

static void test_render_utf8_verbatim_repeat_and_single_braces(void) {
    const char *names[] = {"agent_id", "city", "edu_2"};
    const char *vals[] = {"d-01", "新北市", "大學（含）以上"};
    persona_row_t row = make_row(names, vals, 3);
    char *out = render_ok("住在{{city}}，{{city}}。\r\n學歷 {edu} = {{edu_2}}。\r\n", &row);
    EXPECT_STREQ(out, "住在新北市，新北市。 學歷 {edu} = 大學（含）以上。");
    free(out);
    persona_row_free(&row);
}

static void test_render_placeholder_syntax_errors(void) {
    const char *vals[] = {"d-01", "37", "x", "y", "z"};
    persona_row_t row = make_row(FOUR_NAMES, vals, 5);
    expect_render_error("Age {{age.\n", &row, "no closing");
    expect_render_error("Age {{age\n}}\n", &row, "no closing"); /* closing on the next line does not count */
    expect_render_error("Age {{}}.\n", &row, "empty placeholder name");
    expect_render_error("Age {{Age}}.\n", &row, "[a-z0-9_]+");
    expect_render_error("Age {{ age }}.\n", &row, "[a-z0-9_]+");
    expect_render_error("Age {{a-b}}.\n", &row, "[a-z0-9_]+");
    expect_render_error("Age {{{age}}}.\n", &row, "[a-z0-9_]+");
    expect_render_error("Age {{age}}.\nOops }} here.\n", &row, "line 2: stray");
    expect_render_error("Age {{age}}}}.\n", &row, "stray");
    /* Syntax errors are reported even on lines that would be dropped. */
    const char *vals_empty[] = {"d-01", "37", "", "y", "z"};
    persona_row_t row2 = make_row(FOUR_NAMES, vals_empty, 5);
    expect_render_error("Age {{age}}.\nEdu {{education}} {{Bad}}.\n", &row2, "[a-z0-9_]+");
    persona_row_free(&row2);
    persona_row_free(&row);
}

static void test_render_no_background_is_an_error(void) {
    const char *vals[] = {"d-07", "", "", "", ""};
    persona_row_t row = make_row(FOUR_NAMES, vals, 5);
    expect_render_error("Age {{age}}.\nEdu {{education}}.\nFixed line.\n", &row, "no background");
    expect_render_error("Age {{age}}.\n", &row, "d-07");
    /* A template without any placeholder can never describe a background. */
    const char *full[] = {"d-07", "37", "x", "y", "z"};
    persona_row_t row2 = make_row(FOUR_NAMES, full, 5);
    expect_render_error("Just a fixed line.\n", &row2, "no background");
    expect_render_error("", &row2, "no background");
    expect_render_error(" \n\t\n", &row2, "no background");
    persona_row_free(&row2);
    persona_row_free(&row);
}

static void test_render_rejects_unsafe_values(void) {
    const char *names[] = {"agent_id", "age", "other"};
    const char *bad_values[] = {"a {{x}} b", "a }} b", "two\nlines", "tab\there", "cr\rhere", "del\x7f"};
    const char *needles[] = {"\"{{\"", "\"}}\"", "control", "control", "control", "control"};
    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        const char *vals[] = {"d-03", bad_values[i], "ok"};
        persona_row_t row = make_row(names, vals, 3);
        expect_render_error("Age {{age}}.\nOther {{other}}.\n", &row, needles[i]);
        expect_render_error("Age {{age}}.\nOther {{other}}.\n", &row, "\"age\" for agent \"d-03\"");
        persona_row_free(&row);
    }
}

/* ---- section 3: persona table CSV ---------------------------------------------------- */

static void test_csv_python_quote_minimal(void) {
    /* What csv.writer(f, quoting=QUOTE_MINIMAL, lineterminator="\n") emits. */
    const char *csv =
        "agent_id,age,education,household_income,household_type\n"
        "demographic-01,37 years old,a bachelor's degree,\"NT$1,000,000 to NT$1,199,999\",a couple\n"
        "demographic-02,,\"a \"\"junior\"\" college\",,\"\"\n"
        "demographic-10,60 歲,高中職,\"新臺幣 50 萬元, 以下\",單人家戶\n";
    persona_row_t r1 = parse_ok(csv, "demographic-01");
    assert(r1.count == 5);
    EXPECT_STREQ(persona_row_get(&r1, "agent_id"), "demographic-01");
    EXPECT_STREQ(persona_row_get(&r1, "household_income"), "NT$1,000,000 to NT$1,199,999");
    EXPECT_STREQ(persona_row_get(&r1, "education"), "a bachelor's degree");
    assert(persona_row_get(&r1, "region") == NULL);
    persona_row_free(&r1);

    persona_row_t r2 = parse_ok(csv, "demographic-02");
    EXPECT_STREQ(persona_row_get(&r2, "age"), "");
    EXPECT_STREQ(persona_row_get(&r2, "education"), "a \"junior\" college");
    EXPECT_STREQ(persona_row_get(&r2, "household_income"), "");
    EXPECT_STREQ(persona_row_get(&r2, "household_type"), "");
    persona_row_free(&r2);

    persona_row_t r10 = parse_ok(csv, "demographic-10");
    EXPECT_STREQ(persona_row_get(&r10, "household_income"), "新臺幣 50 萬元, 以下");
    persona_row_free(&r10);

    /* Exact match only: "demographic-1" is neither -01 nor -10. */
    expect_parse_error(csv, strlen(csv), "demographic-1", "\"demographic-1\" is not in the persona table");
    expect_parse_error(csv, strlen(csv), " demographic-01", "not in the persona table");
}

static void test_csv_crlf_bom_blank_lines_and_eof(void) {
    const char *csv =
        "\xEF\xBB\xBF"
        "agent_id,age\r\n"
        "\r\n"
        "a1,30\r\n"
        "\n"
        "a2,\"4,0\"\r\n"
        "a3,";  /* no final newline, trailing empty field */
    persona_row_t r1 = parse_ok(csv, "a1");
    EXPECT_STREQ(r1.names[0], "agent_id"); /* BOM stripped from the first name */
    EXPECT_STREQ(persona_row_get(&r1, "age"), "30");
    persona_row_free(&r1);
    persona_row_t r2 = parse_ok(csv, "a2");
    EXPECT_STREQ(persona_row_get(&r2, "age"), "4,0");
    persona_row_free(&r2);
    persona_row_t r3 = parse_ok(csv, "a3");
    EXPECT_STREQ(persona_row_get(&r3, "age"), "");
    persona_row_free(&r3);

    /* Quoted field at the very end of the input, no newline. */
    const char *csv2 = "age,agent_id\n41,\"b1\"";
    persona_row_t rb = parse_ok(csv2, "b1");
    EXPECT_STREQ(persona_row_get(&rb, "age"), "41");
    persona_row_free(&rb);

    /* A header-only table is valid but contains nobody. */
    const char *csv3 = "agent_id,age\n";
    expect_parse_error(csv3, strlen(csv3), "a1", "not in the persona table");
}

static void test_csv_structural_errors(void) {
    const char *t;
    t = "id,age\na1,30\n";
    expect_parse_error(t, strlen(t), "a1", "no agent_id column");
    t = "agent_id,age,age\na1,30,31\n";
    expect_parse_error(t, strlen(t), "a1", "duplicate column name \"age\"");
    t = "agent_id,,age\na1,,30\n";
    expect_parse_error(t, strlen(t), "a1", "empty name");
    t = "agent_id,age\na1,30\na2,30,extra\n";
    expect_parse_error(t, strlen(t), "a1", "line 3 has 3 fields but the header has 2");
    t = "agent_id,age\na1\n";
    expect_parse_error(t, strlen(t), "a1", "line 2 has 1 fields");
    t = "agent_id,age\na1,30\na2,31\na1,32\n";
    expect_parse_error(t, strlen(t), "a1", "\"a1\" appears more than once (lines 2 and 4)");
    t = "agent_id,age\na1,\"30\n";
    expect_parse_error(t, strlen(t), "a1", "line break inside a quoted field");
    t = "agent_id,age\na1,\"30";
    expect_parse_error(t, strlen(t), "a1", "unterminated quoted field");
    t = "agent_id,age\na1,\"3\r\n0\"\n";
    expect_parse_error(t, strlen(t), "a1", "line break inside a quoted field");
    t = "agent_id,age\na1,3\"0\n";
    expect_parse_error(t, strlen(t), "a1", "quote character inside an unquoted field");
    t = "agent_id,age\na1,\"30\"x\n";
    expect_parse_error(t, strlen(t), "a1", "after a closing quote");
    t = "agent_id,age\ra1,30\n";
    expect_parse_error(t, strlen(t), "a1", "carriage return");
    t = "";
    expect_parse_error(t, 0, "a1", "empty file");
    t = "\n\n";
    expect_parse_error(t, strlen(t), "a1", "empty file");
    t = "agent_id,age\na1,30\n";
    expect_parse_error(t, strlen(t), "", "agent_id to look up is empty");
    const char with_nul[] = "agent_id,age\na1,3\0" "0\n";
    expect_parse_error(with_nul, sizeof(with_nul) - 1, "a1", "NUL byte");
}

static void test_csv_load_from_file(void) {
    const char *path = write_temp_file("table.csv", "agent_id,age\nd-01,37\n");
    persona_row_t row;
    char *err = NULL;
    assert(persona_table_load_row(path, "d-01", &row, &err) == 0);
    assert(err == NULL);
    EXPECT_STREQ(persona_row_get(&row, "age"), "37");
    persona_row_free(&row);

    char missing[1024];
    snprintf(missing, sizeof(missing), "%s/does-not-exist.csv", g_temp_dir);
    assert(persona_table_load_row(missing, "d-01", &row, &err) == -1);
    EXPECT_CONTAINS(err, "cannot read persona table");
    EXPECT_CONTAINS(err, missing);
    free(err);

    /* Errors name the file, so the startup message says what to fix. */
    assert(persona_table_load_row(path, "d-99", &row, &err) == -1);
    EXPECT_CONTAINS(err, path);
    EXPECT_CONTAINS(err, "\"d-99\"");
    free(err);
}

/* ---- section 1: composition ----------------------------------------------------------- */

static void test_trim_and_compose(void) {
    char *t = persona_trim_dup(" \t\r\n 臺灣 retail \n\n");
    EXPECT_STREQ(t, "臺灣 retail");
    free(t);
    t = persona_trim_dup("\n \n");
    EXPECT_STREQ(t, "");
    free(t);

    char *c = persona_compose_system_prompt(NULL, "BASE\n");
    EXPECT_STREQ(c, "BASE\n");
    free(c);
    c = persona_compose_system_prompt("PERSONA", "BASE\n");
    EXPECT_STREQ(c, "PERSONA\n\nBASE\n");
    free(c);
}

static void test_build_with_temp_prompts(void) {
    write_temp_file("system.md", "Shared rules.\n\nLine two.\n");
    write_temp_file("retail.md", "\n  Retail persona text.\n\n");
    write_temp_file("demographic.md", "You are {{age}}.\nYou studied {{education}}.\n");
    const char *table = write_temp_file("personas.csv", "agent_id,age,education\nd-01,37,\nd-02,,\n");
    char missing_table[1024];
    snprintf(missing_table, sizeof(missing_table), "%s/missing.csv", g_temp_dir);

    char *err = (char *)"sentinel";
    /* neutral and retail never read the table, even a missing one */
    char *p = persona_build_system_prompt(g_temp_dir, "neutral", missing_table, "x", &err);
    EXPECT_STREQ(p, "Shared rules.\n\nLine two.\n");
    assert(err == NULL);
    free(p);
    p = persona_build_system_prompt(g_temp_dir, "retail", missing_table, "x", &err);
    EXPECT_STREQ(p, "Retail persona text.\n\nShared rules.\n\nLine two.\n");
    free(p);
    p = persona_build_system_prompt(g_temp_dir, "demographic", table, "d-01", &err);
    EXPECT_STREQ(p, "You are 37.\n\nShared rules.\n\nLine two.\n");
    free(p);

    /* errors */
    assert(persona_build_system_prompt(g_temp_dir, "Neutral", table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, "unknown prompt profile \"Neutral\"");
    free(err);
    assert(persona_build_system_prompt(g_temp_dir, "demographic", table, "d-02", &err) == NULL);
    EXPECT_CONTAINS(err, "no background");
    free(err);
    assert(persona_build_system_prompt(g_temp_dir, "demographic", table, "demographic-07", &err) == NULL);
    EXPECT_CONTAINS(err, "\"demographic-07\" is not in the persona table");
    free(err);
    assert(persona_build_system_prompt(g_temp_dir, "demographic", missing_table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, missing_table);
    free(err);

    write_temp_file("retail.md", " \n\t\n");
    assert(persona_build_system_prompt(g_temp_dir, "retail", table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, "retail.md is empty");
    free(err);

    write_temp_file("demographic.md", "You are {{age.\n");
    assert(persona_build_system_prompt(g_temp_dir, "demographic", table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, "no closing");
    free(err);

    char empty_dir[1024];
    snprintf(empty_dir, sizeof(empty_dir), "%s/no-such-prompts-dir", g_temp_dir);
    assert(persona_build_system_prompt(empty_dir, "neutral", table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, "shared system prompt");
    EXPECT_CONTAINS(err, "system.md");
    free(err);

    write_temp_file("system.md", "\n");
    assert(persona_build_system_prompt(g_temp_dir, "neutral", table, "d-01", &err) == NULL);
    EXPECT_CONTAINS(err, "system.md is empty");
    free(err);
}

/* ---- research validity with the REAL prompts ------------------------------------------- */

/* Same probing as tests/test_agent_runner.c, plus the source-tree path
 * compiled in by tests/CMakeLists.txt for out-of-tree build directories. */
static const char *find_real_prompts_dir(void) {
    static const char *const candidates[] = {"prompts", "../prompts", "../../prompts", "../../../prompts"};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        char probe[512];
        snprintf(probe, sizeof(probe), "%s/system.md", candidates[i]);
        if (access(probe, R_OK) == 0) return candidates[i];
    }
#ifdef TEST_REPO_PROMPTS_DIR
    if (access(TEST_REPO_PROMPTS_DIR "/system.md", R_OK) == 0) return TEST_REPO_PROMPTS_DIR;
#endif
    return NULL;
}

/* Replaces every `needle` in `hay` (heap result). */
static char *replace_all(const char *hay, const char *needle, const char *rep) {
    size_t nl = strlen(needle), rl = strlen(rep), count = 0;
    for (const char *p = strstr(hay, needle); p != NULL; p = strstr(p + nl, needle)) count++;
    size_t size = strlen(hay) + count * rl + 1;
    char *out = (char *)malloc(size);
    assert(out != NULL);
    char *w = out;
    const char *p = hay;
    for (const char *hit = strstr(p, needle); hit != NULL; hit = strstr(p, needle)) {
        memcpy(w, p, (size_t)(hit - p));
        w += hit - p;
        memcpy(w, rep, rl);
        w += rl;
        p = hit + nl;
    }
    strcpy(w, p);
    return out;
}

static void test_real_prompts_research_invariants(void) {
    const char *dir = find_real_prompts_dir();
    if (dir == NULL) {
        fprintf(stderr, "test_persona: cannot locate the repo's prompts/system.md\n");
        abort();
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/system.md", dir);
    char *base = read_file(path);
    snprintf(path, sizeof(path), "%s/retail.md", dir);
    char *retail_raw = read_file(path);
    snprintf(path, sizeof(path), "%s/demographic.md", dir);
    char *tmpl = read_file(path);
    assert(base != NULL && retail_raw != NULL && tmpl != NULL);

    const char *age = "37 years old";
    const char *education = "a bachelor's degree";
    const char *income = "between NT$1,000,000 and NT$1,499,999";
    const char *type = "a married couple with children";
    const char *table = write_temp_file(
        "real_personas.csv",
        "agent_id,age,education,household_income,household_type\n"
        "demographic-01,37 years old,a bachelor's degree,\"between NT$1,000,000 and NT$1,499,999\","
        "a married couple with children\n"
        "demographic-02,37 years old,,\"between NT$1,000,000 and NT$1,499,999\","
        "a married couple with children\n");

    const char *profiles[] = {"neutral", "retail", "demographic"};
    char *prompts[3];
    for (size_t i = 0; i < 3; i++) {
        char *err = NULL;
        prompts[i] = persona_build_system_prompt(dir, profiles[i], table, "demographic-01", &err);
        if (prompts[i] == NULL) {
            fprintf(stderr, "%s: %s\n", profiles[i], err ? err : "(null)");
            abort();
        }
        /* The shared instructions are identical for every group. */
        assert(ends_with(prompts[i], base));
    }
    /* neutral: nothing at all in front of system.md */
    assert(strcmp(prompts[0], base) == 0);
    /* retail: exactly trim(retail.md) + blank line + system.md */
    char *retail = persona_trim_dup(retail_raw);
    char *expected_retail = persona_compose_system_prompt(retail, base);
    EXPECT_STREQ(prompts[1], expected_retail);
    free(expected_retail);
    free(retail);

    /* demographic: all four values present, no template syntax left */
    size_t persona_len = strlen(prompts[2]) - strlen(base);
    assert(persona_len > 2 && memcmp(prompts[2] + persona_len - 2, "\n\n", 2) == 0);
    char *persona_full = (char *)malloc(persona_len - 1);
    assert(persona_full != NULL);
    memcpy(persona_full, prompts[2], persona_len - 2);
    persona_full[persona_len - 2] = '\0';
    EXPECT_CONTAINS(persona_full, age);
    EXPECT_CONTAINS(persona_full, education);
    EXPECT_CONTAINS(persona_full, income);
    EXPECT_CONTAINS(persona_full, type);
    assert(strstr(persona_full, "{{") == NULL && strstr(persona_full, "}}") == NULL);
    assert(strchr(persona_full, '\n') == NULL); /* one paragraph */

    /* With education unavailable, exactly the education sentence goes. */
    const char *edu_line_start = strstr(tmpl, "{{education}}");
    assert(edu_line_start != NULL);
    while (edu_line_start > tmpl && edu_line_start[-1] != '\n') edu_line_start--;
    const char *edu_line_end = strchr(edu_line_start, '\n');
    if (edu_line_end == NULL) edu_line_end = edu_line_start + strlen(edu_line_start);
    char *edu_line = (char *)malloc((size_t)(edu_line_end - edu_line_start) + 1);
    assert(edu_line != NULL);
    memcpy(edu_line, edu_line_start, (size_t)(edu_line_end - edu_line_start));
    edu_line[edu_line_end - edu_line_start] = '\0';
    char *edu_line_trimmed = persona_trim_dup(edu_line);
    char *edu_sentence = replace_all(edu_line_trimmed, "{{education}}", education);
    assert(strstr(edu_sentence, "{{") == NULL); /* the template keeps education on its own line */

    const char *hit = strstr(persona_full, edu_sentence);
    assert(hit != NULL);
    size_t cut_start = (size_t)(hit - persona_full);
    size_t cut_len = strlen(edu_sentence);
    if (persona_full[cut_start + cut_len] == ' ') {
        cut_len++; /* the joining space after it */
    } else if (cut_start > 0 && persona_full[cut_start - 1] == ' ') {
        cut_start--; /* last sentence: the joining space before it */
        cut_len++;
    }
    char *expected_without_edu = (char *)malloc(strlen(persona_full) + 1);
    assert(expected_without_edu != NULL);
    memcpy(expected_without_edu, persona_full, cut_start);
    strcpy(expected_without_edu + cut_start, persona_full + cut_start + cut_len);

    char *err = NULL;
    char *no_edu = persona_build_system_prompt(dir, "demographic", table, "demographic-02", &err);
    assert(no_edu != NULL);
    assert(ends_with(no_edu, base));
    size_t no_edu_persona_len = strlen(no_edu) - strlen(base) - 2;
    no_edu[no_edu_persona_len] = '\0';
    EXPECT_STREQ(no_edu, expected_without_edu);
    EXPECT_CONTAINS(no_edu, age);
    EXPECT_CONTAINS(no_edu, income);
    EXPECT_CONTAINS(no_edu, type);
    assert(strstr(no_edu, education) == NULL);
    assert(strstr(no_edu, "{{") == NULL && strstr(no_edu, "}}") == NULL);

    free(no_edu);
    free(expected_without_edu);
    free(edu_sentence);
    free(edu_line_trimmed);
    free(edu_line);
    free(persona_full);
    for (size_t i = 0; i < 3; i++) free(prompts[i]);
    free(tmpl);
    free(retail_raw);
    free(base);
}

int main(void) {
    temp_dir_create();

    test_render_basic_join_and_trim();
    test_render_drops_line_with_any_empty_placeholder();
    test_render_missing_column_counts_as_unavailable();
    test_render_utf8_verbatim_repeat_and_single_braces();
    test_render_placeholder_syntax_errors();
    test_render_no_background_is_an_error();
    test_render_rejects_unsafe_values();

    test_csv_python_quote_minimal();
    test_csv_crlf_bom_blank_lines_and_eof();
    test_csv_structural_errors();
    test_csv_load_from_file();

    test_trim_and_compose();
    test_build_with_temp_prompts();

    test_real_prompts_research_invariants();

    temp_dir_remove();
    printf("test_persona: ALL TESTS PASSED\n");
    return 0;
}
