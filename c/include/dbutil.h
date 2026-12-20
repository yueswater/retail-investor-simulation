#ifndef AI_TRADING_DBUTIL_H
#define AI_TRADING_DBUTIL_H

#include <sqlite3.h>

/* Opens (creating if necessary) the SQLite database at db_path, then
 * executes the full contents of schema_sql_path (sql/banking_schema.sql)
 * against it via sqlite3_exec -- CREATE TABLE/INDEX IF NOT EXISTS
 * statements, so this is safe to call every time the app/tests start,
 * including against an existing populated DB. Also sets a busy_timeout
 * and enables foreign_keys. Returns 0 on success, -1 on failure (and
 * closes db on failure). Pass db_path = ":memory:" for an ephemeral
 * in-process database (used by the unit tests). */
int db_open_with_schema(const char *db_path, const char *schema_sql_path, sqlite3 **out_db);

#endif /* AI_TRADING_DBUTIL_H */
