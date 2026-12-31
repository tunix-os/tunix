// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// The CLI builds its own copy of SQLite. Exercise the installed archive
// separately, including catalog reads, a transactional update and reporting.
#include <sqlite3.h>
#include <stdio.h>

int main(void) {
    sqlite3* db = NULL;
    sqlite3_stmt* find = NULL;
    if (sqlite3_open_v2("catalog.db", &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT path FROM packages JOIN files USING(id) WHERE name=?1", -1,
                           &find, NULL) != SQLITE_OK)
        return 1;

    for (int i = 1; i <= 15000; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "package-%06d", i);
        if (sqlite3_bind_text(find, 1, name, -1, SQLITE_TRANSIENT) != SQLITE_OK)
            return 1;
        int status = sqlite3_step(find);
        if (status != (i % 12 == 11 ? SQLITE_DONE : SQLITE_ROW))
            return 1;
        if (status == SQLITE_ROW && sqlite3_column_bytes(find, 0) != 23)
            return 1;
        if (sqlite3_reset(find) != SQLITE_OK)
            return 1;
    }
    if (sqlite3_finalize(find) != SQLITE_OK ||
        sqlite3_exec(db,
                     "BEGIN IMMEDIATE;"
                     "CREATE INDEX revision ON packages(revision);"
                     "UPDATE packages SET revision=revision+1 WHERE id%5=0;"
                     "COMMIT;",
                     NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_changes(db) != 3000)
        return 1;

    sqlite3_stmt* report = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT revision,count(*),sum(id) FROM packages "
                           "GROUP BY revision ORDER BY revision",
                           -1, &report, NULL) != SQLITE_OK)
        return 1;
    int rows = 0;
    sqlite3_int64 total = 0;
    int status;
    while ((status = sqlite3_step(report)) == SQLITE_ROW) {
        rows += sqlite3_column_int(report, 1);
        total += sqlite3_column_int64(report, 2);
    }
    return status != SQLITE_DONE || rows != 15000 || total != 15000LL * 15001 / 2 ||
           sqlite3_finalize(report) != SQLITE_OK || sqlite3_close(db) != SQLITE_OK;
}
