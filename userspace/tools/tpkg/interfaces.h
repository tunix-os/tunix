// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_INTERFACES_H
#define TPKG_INTERFACES_H

#include <solv/repo.h>
#include <sqlite3.h>

/** Add binary requirements to the same solver as ordinary package relations.
 *  A signed supplement is permitted only for an unannotated legacy archive. */
void solver_interfaces(sqlite3* db, Repo* repo, Solvable* item, const char* manifest,
                       const char* supplement);

#endif
