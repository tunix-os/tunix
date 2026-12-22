// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Requested usable bytes of a live allocation. NULL returns zero.
size_t malloc_usable_size(void*);
/// Release idle size-class groups. Pad is the number of spare bytes to retain.
int malloc_trim(size_t pad);

#ifdef __cplusplus
}
#endif
