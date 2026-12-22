// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/vm.h>
#include <tunix/memfd.h>
#define MFD_CLOEXEC TU_MFD_CLOEXEC
#define MFD_ALLOW_SEALING TU_MFD_ALLOW_SEALING
#define MFD_NOEXEC_SEAL TU_MFD_NOEXEC_SEAL
#include <tunix.h>
/* Also expose the anonymous mapping flags to configure-time feature probes. */
#define MAP_ANONYMOUS TU_MAP_ANONYMOUS
#define MAP_ANON MAP_ANONYMOUS
#define MAP_STACK TU_MAP_STACK
#define MAP_FIXED TU_MAP_FIXED
#define MAP_FIXED_NOREPLACE TU_MAP_FIXED_NOREPLACE
#define MAP_NORESERVE TU_MAP_NORESERVE
#define MAP_POPULATE TU_MAP_POPULATE
#define MREMAP_MAYMOVE TU_MREMAP_MAYMOVE
#define MREMAP_FIXED TU_MREMAP_FIXED
#define POSIX_MADV_NORMAL TU_FADV_NORMAL
#define POSIX_MADV_RANDOM TU_FADV_RANDOM
#define POSIX_MADV_SEQUENTIAL TU_FADV_SEQUENTIAL
#define POSIX_MADV_WILLNEED TU_FADV_WILLNEED
#define POSIX_MADV_DONTNEED TU_FADV_DONTNEED
#define MADV_NORMAL TU_MADV_NORMAL
#define MADV_RANDOM TU_MADV_RANDOM
#define MADV_SEQUENTIAL TU_MADV_SEQUENTIAL
#define MADV_WILLNEED TU_MADV_WILLNEED
#define MADV_DONTNEED TU_MADV_DONTNEED
#define MADV_FREE TU_MADV_FREE
#define MADV_DONTFORK TU_MADV_DONTFORK
#define MADV_DOFORK TU_MADV_DOFORK
#define MADV_HUGEPAGE TU_MADV_HUGEPAGE
#define MADV_NOHUGEPAGE TU_MADV_NOHUGEPAGE
#define MADV_WIPEONFORK TU_MADV_WIPEONFORK
#define MADV_KEEPONFORK TU_MADV_KEEPONFORK
#define MADV_COLD TU_MADV_COLD
#define MADV_PAGEOUT TU_MADV_PAGEOUT
#define MADV_POPULATE_READ TU_MADV_POPULATE_READ
#define MADV_POPULATE_WRITE TU_MADV_POPULATE_WRITE
#define MADV_COLLAPSE TU_MADV_COLLAPSE
#define MCL_CURRENT TU_MCL_CURRENT
#define MCL_FUTURE TU_MCL_FUTURE

#ifdef __cplusplus
extern "C" {
#endif
/** Resize an ordinary mapping. FIXED requires MAYMOVE and a fifth address argument.
 * An overlapping destination, a protected region or a split source is rejected. */
void* mremap(void*, size_t old_bytes, size_t new_bytes, int flags, ...);
/** Return one low-bit residency sample per page. Samples may be stale on return. */
int mincore(void*, size_t bytes, unsigned char* vector);
/** Return an unlinked pageable regular file, initially empty. Use ftruncate
 * or write to extend it and F_ADD_SEALS to restrict it across transfers. */
int memfd_create(const char* name, unsigned flags);
int shm_open(const char*, int flags, mode_t);
int shm_unlink(const char*);
/** Apply range advice. DONTNEED discards private contents, FREE permits
 * deferred discard. Returns -1 and sets errno on failure. */
int madvise(void*, size_t, int);
int posix_madvise(void*, size_t, int);
int mlock(const void*, size_t);
int munlock(const void*, size_t);
int mlockall(int);
int munlockall(void);
#ifdef __cplusplus
}
#endif
