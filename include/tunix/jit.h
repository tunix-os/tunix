// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

enum { TU_JIT = 590 };

/** Operations for TU_JIT. Unused address and byte length must be zero. */
enum tunix_jit_operation {
    TU_JIT_QUERY,
    TU_JIT_ALLOCATE,
    TU_JIT_PUBLISH,
    TU_JIT_DISABLE,
    TU_JIT_RESERVE,
    TU_JIT_COMMIT,
    TU_JIT_DISCARD
};

#ifdef __cplusplus
extern "C" {
#endif

/** Return 1 when this image may currently compile code, 0 otherwise.
 * This is a hint for choosing an interpreter. It reserves no authority. */
int tunix_jit_available(void);

/** Allocate a private RW/NX code draft, rounded up to whole pages.
 * Returns MAP_FAILED and sets errno on failure. Never share a page between
 * independently published batches. Discard unused drafts with munmap(). */
void* tunix_jit_allocate(size_t bytes);

/** Reserve inaccessible address space for a compiler that uses relative
 * branches. No code pages are funded yet. Returns MAP_FAILED on error.
 * Release the range with munmap() after retiring all active callers. */
void* tunix_jit_reserve(size_t bytes);

/** Fund a page-aligned subrange of a JIT reservation as a fresh, zeroed
 * RW/NX draft. On failure returns -1 with errno, leaving the reservation
 * intact. Never replaces live code or ordinary anonymous memory. */
int tunix_jit_commit(void* base, size_t bytes);

/** Seal a complete draft RX. Finish all writes before calling, then release-
 * publish the entry points to readers only on success. There is no reopening
 * or writable alias. Retire with munmap() after all callers have quiesced.
 * Returns 0, or -1 with errno (including EACCES on policy withdrawal). */
int tunix_jit_publish(void* base, size_t bytes);

/** After quiescence retire one entire draft or sealed batch, restoring
 * inaccessible address space without a hole. A new commit receives new
 * storage. Returns -1 with errno for a partial or unrelated range. */
int tunix_jit_discard(void* base, size_t bytes);

/** Irreversibly decline new native JIT allocations and publication across
 * fork and exec. Does not withdraw previously published code. Subsequent
 * images also start with restricted executable mappings. Returns 0 or -1. */
int tunix_jit_disable(void);

#ifdef __cplusplus
}
#endif
