// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define GLOB_ERR 1
#define GLOB_MARK 2
#define GLOB_NOSORT 4
#define GLOB_DOOFFS 8
#define GLOB_NOCHECK 16
#define GLOB_APPEND 32
#define GLOB_NOESCAPE 64
#define GLOB_NOSPACE 1
#define GLOB_ABORTED 2
#define GLOB_NOMATCH 3

/** POSIX pathname expansion. No brace, tilde, alternate-dir or recursive '**'
 * extensions. Entries and vector are owned by globfree; offsets remain NULL. */
typedef struct {
    size_t gl_pathc;
    char** gl_pathv;
    size_t gl_offs;
} glob_t;

int glob(const char*, int, int (*)(const char*, int), glob_t*);
void globfree(glob_t*);
#ifdef __cplusplus
}
#endif
