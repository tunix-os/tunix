// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

typedef uint64_t fsblkcnt_t;
typedef uint64_t fsfilcnt_t;
#define ST_RDONLY 1
#define ST_NOSUID 2
#define ST_NODEV 4
#define ST_NOEXEC 8

/** Current allocation counts. f_bavail excludes filesystem-reserved blocks even
 * for root. Namespace restrictions are additive; queries do not synchronize IO.
 * Unknown backends fail with ENOTSUP rather than inventing free-space counts.
 * Filesystems without fixed inode pools use UINT64_MAX for inode counts. */
struct statvfs {
    unsigned long f_bsize, f_frsize;
    fsblkcnt_t f_blocks, f_bfree, f_bavail;
    fsfilcnt_t f_files, f_ffree, f_favail;
    unsigned long f_fsid, f_flag, f_namemax;
    char f_fstypename[16]; ///< Tunix extension: NUL-terminated descriptive backend name.
};

#ifdef __cplusplus
extern "C" {
#endif
int statvfs(const char*, struct statvfs*);
int fstatvfs(int, struct statvfs*);
#ifdef __cplusplus
}
#endif
