#include "dbutil.h"

#include <stdio.h>
#include <stdlib.h>

static char *read_whole_file(const char *path, long *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t read = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[read] = '\0';
    if (out_len) *out_len = (long)read;
    return buf;
}

int db_open_with_schema(const char *db_path, const char *schema_sql_path, sqlite3 **out_db) {
    sqlite3 *db = NULL;
    if (sqlite3_open(db_path, &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }

    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "PRAGMA foreign_keys = ON;", NULL, NULL, NULL);

    char *schema_sql = read_whole_file(schema_sql_path, NULL);
    if (!schema_sql) {
        sqlite3_close(db);
        return -1;
    }

    char *errmsg = NULL;
    int rc = sqlite3_exec(db, schema_sql, NULL, NULL, &errmsg);
    free(schema_sql);
    if (rc != SQLITE_OK) {
        if (errmsg) sqlite3_free(errmsg);
        sqlite3_close(db);
        return -1;
    }

    *out_db = db;
    return 0;
}
