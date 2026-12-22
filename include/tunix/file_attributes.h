// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Truncate a regular file by pathname. Arguments are a NUL-terminated
 * pathname and the new length in bytes. No descriptor is installed. */
#define TU_TRUNCATE 76

/** Linux x86-64 ioctl numbers. These commands exchange a single uint32_t
 * even though their historical encoding includes sizeof(long). GET requires
 * IOCTL and STAT. SET requires IOCTL and METADATA plus inode ownership. */
#define TU_FS_IOC_GETFLAGS 0x80086601UL
#define TU_FS_IOC_SETFLAGS 0x40086602UL
#define TU_FS_IOC_GETVERSION 0x80087601UL

/** Visible disk flags. Extents and directory indexing are managed by
 * the filesystem. Only root may change immutable, append-only or data
 * journal state. The last requires an active ext4 journal. */
#define TU_FS_SYNC_FL 0x00000008u ///< Synchronous file and directory updates.
#define TU_FS_IMMUTABLE_FL 0x00000010u
#define TU_FS_APPEND_FL 0x00000020u
#define TU_FS_NODUMP_FL 0x00000040u
#define TU_FS_NOATIME_FL 0x00000080u
#define TU_FS_INDEX_FL 0x00001000u
#define TU_FS_JOURNAL_DATA_FL 0x00004000u ///< Journal contents on ordered or writeback mounts.
#define TU_FS_DIRSYNC_FL 0x00010000u      ///< Synchronous namespace operations in this directory.
#define TU_FS_TOPDIR_FL 0x00020000u       ///< Spread subdirectory trees across ext4 flex groups.
#define TU_FS_EXTENT_FL 0x00080000u
