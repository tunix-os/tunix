// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/* Additive process VM interfaces. */
enum { TU_MREMAP = 25, TU_MINCORE = 27, TU_MADVISE = 28 };

#define TU_MAP_FIXED 0x10
#define TU_MAP_NORESERVE 0x4000
#define TU_MAP_POPULATE 0x8000
#define TU_MAP_FIXED_NOREPLACE 0x100000
#define TU_MREMAP_MAYMOVE 1
#define TU_MREMAP_FIXED 2

/* Mutually exclusive anonymous mmap placement preferences. They confer no
 * rights and do not restrict the size or address of a reservation. */
#define TU_MAP_STACK 0x20000
#define TU_MAP_HEAP 0x1000000
#define TU_MAP_TLS 0x2000000

/* Native advice can discard private bytes. POSIX advice remains nondestructive. */
#define TU_MADV_NORMAL 0
#define TU_MADV_RANDOM 1
#define TU_MADV_SEQUENTIAL 2
#define TU_MADV_WILLNEED 3
#define TU_MADV_DONTNEED 4
#define TU_MADV_FREE 8
#define TU_MADV_DONTFORK 10
#define TU_MADV_DOFORK 11
#define TU_MADV_HUGEPAGE 14
#define TU_MADV_NOHUGEPAGE 15
#define TU_MADV_WIPEONFORK 18
#define TU_MADV_KEEPONFORK 19
#define TU_MADV_COLD 20
#define TU_MADV_PAGEOUT 21
#define TU_MADV_POPULATE_READ 22
#define TU_MADV_POPULATE_WRITE 23
#define TU_MADV_COLLAPSE 25

enum {
    TU_PR_SET_THP_DISABLE = 41,
    TU_PR_GET_THP_DISABLE = 42,
    TU_PR_THP_DISABLE_EXCEPT_ADVISED = 2
};
