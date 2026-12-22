// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_PLANNER_H
#define TPKG_PLANNER_H

#include "transaction.h"

void install_repository(struct transaction* tx, const char* source, const char* key, int upgrading,
                        int dry_run, int count, char** names);
void autoremove(struct transaction* tx, int dry_run);
#endif
