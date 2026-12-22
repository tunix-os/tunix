// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "database.h"

#include <stddef.h>

int tpkg_database_configure(sqlite3* db) {
    sqlite3_stmt* pragma = NULL;
    int rc = sqlite3_prepare_v2(db, "PRAGMA main.journal_mode=WAL", -1, &pragma, NULL);
    if (rc != SQLITE_OK)
        return rc;

    // SQLite can return the previous mode if the VFS cannot enable WAL.
    rc = sqlite3_step(pragma);
    int wal = 0;
    if (rc == SQLITE_ROW) {
        const unsigned char* mode = sqlite3_column_text(pragma, 0);
        wal = mode && sqlite3_stricmp((const char*)mode, "wal") == 0;
    }
    int result = sqlite3_finalize(pragma);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return rc;
    if (result != SQLITE_OK)
        return result;
    if (!wal)
        return SQLITE_CANTOPEN;

    // synchronous is a per-connection setting, even on a WAL database.
    return sqlite3_exec(db, "PRAGMA main.synchronous=FULL", NULL, NULL, NULL);
}
