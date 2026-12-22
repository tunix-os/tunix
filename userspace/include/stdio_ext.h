// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif
/** Buffer observations require exclusive caller ownership (flockfile when
 * shared). FILE remains opaque; these extensions publish no layout contract. */
size_t __fpending(FILE*);
size_t __freadahead(FILE*);
int __freading(FILE*);
int __fwriting(FILE*);
int __freadable(FILE*);
int __fwritable(FILE*);
size_t __fbufsize(FILE*);
int __flbf(FILE*);
/** Discard buffered input/output, including ungetc, without moving the FD. */
void __fpurge(FILE*);
void __fseterr(FILE*);
#ifdef __cplusplus
}
#endif
