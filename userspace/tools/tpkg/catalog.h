// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#ifndef TPKG_CATALOG_H
#define TPKG_CATALOG_H

#include <stdint.h>
#include <stdio.h>

char* catalog_read(const char* source, const char* key, unsigned char publisher[32]);
FILE* catalog_archive(const char* source, const char* hash, uint64_t length);
#endif
