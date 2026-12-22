// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Linux-compatible x86-64 FIEMAP format. Requires READ, STAT and IOCTL
 * rights on a readable regular file. SYNC also requires SYNC. Extent
 * locations are filesystem-relative observations only. No raw I/O or
 * stable access to the underlying blocks is granted by a report. */
// Linux FIEMAP returns EBADR and the rejected flag bits to its caller.
#define TU_FIEMAP_EBADR 53
#define TU_FS_IOC_FIEMAP 0xc020660bUL
#define TU_FIEMAP_FLAG_SYNC 0x1U
#define TU_FIEMAP_FLAG_XATTR 0x2U
#define TU_FIEMAP_EXTENT_LAST 0x1U
#define TU_FIEMAP_EXTENT_NOT_ALIGNED 0x100U
#define TU_FIEMAP_EXTENT_DATA_INLINE 0x200U
#define TU_FIEMAP_EXTENT_UNWRITTEN 0x800U
#define TU_FIEMAP_EXTENT_MERGED 0x1000U

/** One contiguous run. Holes have no records. Read UNWRITTEN runs as
 * zeroes, even if the medium contains previous contents at that offset. */
struct tunix_fiemap_extent {
    uint64_t fe_logical;  ///< Byte position in the file or attribute area.
    uint64_t fe_physical; ///< Byte position relative to the filesystem start.
    uint64_t fe_length;   ///< Length in bytes, which can include the EOF tail.
    uint64_t fe_reserved64[2];
    uint32_t fe_flags;
    uint32_t fe_reserved[3];
};

/** Pass an array of fm_extent_count slots directly after this header.
 * A zero count queries the total. Resume a short result after the last
 * returned byte range. Concurrent layout changes may affect later batches. */
struct tunix_fiemap {
    uint64_t fm_start;          ///< Inclusive file offset in bytes.
    uint64_t fm_length;         ///< Nonzero byte range. UINT64_MAX includes all allocations.
    uint32_t fm_flags;          ///< Request flags. EBADR returns unsupported bits here.
    uint32_t fm_mapped_extents; ///< Number of output records or count-only result.
    uint32_t fm_extent_count;   ///< Capacity supplied by the caller, in records.
    uint32_t fm_reserved;
    __extension__ struct tunix_fiemap_extent fm_extents[];
};
