// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/ioctl.h>
#include <tunix/fiemap.h>

#define FS_IOC_FIEMAP TU_FS_IOC_FIEMAP
#define fiemap tunix_fiemap
#define fiemap_extent tunix_fiemap_extent
#define FIEMAP_MAX_OFFSET UINT64_MAX
#define FIEMAP_FLAG_SYNC TU_FIEMAP_FLAG_SYNC
#define FIEMAP_FLAG_XATTR TU_FIEMAP_FLAG_XATTR
#define FIEMAP_EXTENT_LAST TU_FIEMAP_EXTENT_LAST
#define FIEMAP_EXTENT_NOT_ALIGNED TU_FIEMAP_EXTENT_NOT_ALIGNED
#define FIEMAP_EXTENT_DATA_INLINE TU_FIEMAP_EXTENT_DATA_INLINE
#define FIEMAP_EXTENT_UNWRITTEN TU_FIEMAP_EXTENT_UNWRITTEN
#define FIEMAP_EXTENT_MERGED TU_FIEMAP_EXTENT_MERGED
