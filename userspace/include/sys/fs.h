// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/ioctl.h>
#include <tunix/file_attributes.h>
#include <tunix/fiemap.h>
#define FS_IOC_FIEMAP TU_FS_IOC_FIEMAP

/** File attribute ioctls use a pointer to a 32-bit word. Preserve unrelated
 * flags across read-modify-write. GETVERSION reads the inode generation.
 * Unknown writable flags fail with ENOTSUP. */
#define FS_IOC_GETFLAGS TU_FS_IOC_GETFLAGS
#define FS_IOC_SETFLAGS TU_FS_IOC_SETFLAGS
#define FS_IOC_GETVERSION TU_FS_IOC_GETVERSION
#define FS_SYNC_FL TU_FS_SYNC_FL
#define FS_DIRSYNC_FL TU_FS_DIRSYNC_FL
#define FS_TOPDIR_FL TU_FS_TOPDIR_FL
#define FS_IMMUTABLE_FL TU_FS_IMMUTABLE_FL
#define FS_APPEND_FL TU_FS_APPEND_FL
#define FS_NODUMP_FL TU_FS_NODUMP_FL
#define FS_NOATIME_FL TU_FS_NOATIME_FL
#define FS_INDEX_FL TU_FS_INDEX_FL
#define FS_JOURNAL_DATA_FL TU_FS_JOURNAL_DATA_FL
#define FS_EXTENT_FL TU_FS_EXTENT_FL
