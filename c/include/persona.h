/*
 * persona.h
 *
 * Builds the system prompt for one agent from the prompt files and, for
 * the demographic profile, one row of the pre-sampled persona table.
 *
 * The experiment compares three prompt profiles:
 *   neutral      system prompt = prompts/system.md, byte for byte
 *   retail       system prompt = trim(prompts/retail.md) + "\n\n" + system.md
 *   demographic  system prompt = render(prompts/demographic.md, row) + "\n\n"
 *                + system.md
 * The comparison is only valid if every profile receives exactly the same
 * shared instructions, so persona_compose_system_prompt() is the single
 * place where a persona block is joined to the base text, and
 * persona_build_system_prompt() is the single place that decides which
 * persona block (if any) a profile gets.
 *
 * Every function that can fail reports why through `error_out`: on failure
 * it returns NULL (or -1) and, when error_out is non-NULL, stores a heap
 * string the caller frees. On success *error_out is set to NULL. Nothing
 * here ever returns a degraded prompt: a demographic agent whose row is
 * missing or unusable is an error, never a silent neutral agent.
 */
#ifndef AI_TRADING_PERSONA_H
#define AI_TRADING_PERSONA_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default location of the persona table; overridden by PERSONA_TABLE_PATH
 * (see agent_runner_config_from_env). */
#define PERSONA_TABLE_DEFAULT_PATH "config/agent_personas.csv"

/* One agent's row of the persona table: parallel arrays of column names
 * (taken from the header, agent_id included) and that agent's cell values.
 * An empty string value means "this variable is unavailable for this
 * agent". */
typedef struct {
    size_t count;
    char **names;
    char **values;
} persona_row_t;

void persona_row_init(persona_row_t *row);
void persona_row_free(persona_row_t *row);

/* Value of column `name` in `row`, or NULL when the table has no such
 * column. An empty string means the column exists but the cell is empty. */
const char *persona_row_get(const persona_row_t *row, const char *name);

/* Parses CSV text (header line first; RFC 4180 subset as written by
 * Python's csv module: quoted fields, "" escapes, commas inside quotes,
 * LF or CRLF line endings, optional leading UTF-8 BOM, blank lines
 * skipped, no newlines inside quoted fields) and extracts the single row
 * whose agent_id column equals `agent_id` exactly. The whole table is
 * validated, not just the matching row. `source_name` only labels error
 * messages (e.g. the file path). Returns 0 on success, -1 on error. */
int persona_table_parse_row(const char *csv_text, size_t csv_len, const char *source_name,
                            const char *agent_id, persona_row_t *out, char **error_out);

/* Reads the file at `path` and calls persona_table_parse_row() on it. */
int persona_table_load_row(const char *path, const char *agent_id, persona_row_t *out,
                           char **error_out);

/* Pure text rendering, no I/O. Renders the demographic template against
 * one row:
 *   - the template is processed line by line; whitespace-only lines are
 *     ignored;
 *   - a placeholder is {{name}} with name in [a-z0-9_]+;
 *   - a line with placeholders is kept only if every placeholder on it has
 *     a non-empty value in `row` (a column missing from the table counts as
 *     no value); otherwise the whole line is dropped;
 *   - a line without placeholders is always kept;
 *   - kept lines are trimmed and joined with single spaces into one
 *     paragraph; values are inserted verbatim.
 * Errors: malformed placeholder, stray "}}", a substituted value that
 * contains "{{", "}}" or a control character, or no placeholder line
 * surviving (the persona would contain no background at all). */
char *persona_render_demographic(const char *template_text, const persona_row_t *row,
                                 char **error_out);

/* Returns a heap copy of `s` without leading/trailing ASCII whitespace. */
char *persona_trim_dup(const char *s);

/* The one place a persona block is joined to the shared instructions.
 * persona == NULL means "no persona" (neutral): returns a copy of `base`.
 * Otherwise returns persona + "\n\n" + base. NULL only on out-of-memory. */
char *persona_compose_system_prompt(const char *persona, const char *base);

/* Reads <prompts_dir>/system.md and, depending on `profile`
 * ("neutral", "retail" or "demographic"), the persona file and the
 * persona table row for `agent_id` (demographic only), and returns the
 * composed system prompt. Any other profile is an error. */
char *persona_build_system_prompt(const char *prompts_dir, const char *profile,
                                  const char *persona_table_path, const char *agent_id,
                                  char **error_out);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_PERSONA_H */
