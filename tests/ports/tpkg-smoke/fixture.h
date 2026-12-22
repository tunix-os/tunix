// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_FIXTURE_H
#define TPKG_FIXTURE_H

#include <sqlite3.h>

#define EXECUTABLE "/usr/bin/tpkg-smoke"

void require(int condition, const char* context);
void sql(sqlite3* db, const char* statement);
int scalar(sqlite3* db, const char* statement);
sqlite3* connect_db(const char* path);
void wal_test(void);
int wal_child(int argc, char** argv);

#endif
