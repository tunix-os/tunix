// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_DATABASE_H
#define TPKG_DATABASE_H

#include <sqlite3.h>

#define TPKG_DATABASE_PATH "/var/lib/tpkg/installed.db"

/** Set the installed database's journal mode and this connection's sync policy.
 *  Call on a writable connection, outside any transaction. Returns a SQLite
 *  result code. A mode change refused by SQLite is reported as an error.
 */
int tpkg_database_configure(sqlite3* db);

#endif
