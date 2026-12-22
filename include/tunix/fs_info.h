// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/* Native filesystem observations. Counts are current allocation snapshots, not
 * a reservation, persistence guarantee, or authority to mutate a mount. */
enum { TU_FS_READONLY = 1, TU_FS_NOSUID = 2, TU_FS_NODEV = 4, TU_FS_NOEXEC = 8 };

/** Fixed v1 native layout. New extensions need a separate versioned record;
 * the existing statvfs conversion must keep its size and field offsets. */
struct tunix_fs_info {
    uint64_t block_bytes, fragment_bytes;           ///< Preferred IO unit and count unit, bytes.
    uint64_t blocks, blocks_free, blocks_available; ///< Total/free/non-reserved units.
    uint64_t inodes, inodes_free, inodes_available; ///< Allocation snapshot; UINT64_MAX if no fixed pool.
    uint64_t filesystem, flags, name_max; ///< Boot-local ID, attachment policies, name limit.
    char type[16]; ///< NUL-terminated descriptive backend name, not a driver identity.
};

struct tunix_utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65];
};

#ifdef __cplusplus
static_assert(sizeof(tunix_fs_info) == 104 && sizeof(tunix_utsname) == 325);
#endif
