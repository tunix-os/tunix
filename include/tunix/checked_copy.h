// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Recoverable application-buffer copying, not an IPC transaction primitive.
 * The caller still owns synchronization, range lifetime and protocol validation.
 * A failed copy may alter a prefix; do not replay an accepted request solely
 * because copying its result faulted. Overlapping ranges are unsupported.
 * @see [Checked-copy contract](checked-copy.md)
 * @see [Native service author guide](native-services.md)
 */
#pragma once
#include <stddef.h>

/* Tunix private auxiliary tag. Entry implements v1: return uncopied bytes,
 * never errno. A failure may have modified a prefix; overlap is unsupported. */
#define TU_AT_CHECKED_COPY_V1 0x54550002UL
#ifdef __cplusplus
extern "C" {
#endif
size_t tunix_copy_checked(void* destination, const void* source, size_t bytes);
#ifdef __cplusplus
}
#endif
