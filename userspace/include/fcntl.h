// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/memfd.h>

#define F_ADD_SEALS TU_F_ADD_SEALS
#define F_GET_SEALS TU_F_GET_SEALS
#define F_SEAL_SEAL TU_F_SEAL_SEAL
#define F_SEAL_SHRINK TU_F_SEAL_SHRINK
#define F_SEAL_GROW TU_F_SEAL_GROW
#define F_SEAL_WRITE TU_F_SEAL_WRITE
#define F_SEAL_FUTURE_WRITE TU_F_SEAL_FUTURE_WRITE
#define F_SEAL_EXEC TU_F_SEAL_EXEC

/* Numeric macros support both C expressions and preprocessor feature checks.
 * Native ABI values are verified by the SDK header contract tests. */
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_SETPIPE_SZ 1031
#define F_GETPIPE_SZ 1032
#define F_GETLK 5
#define F_SETLK 6
#define F_SETLKW 7
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

struct flock {
    short l_type, l_whence;
    off_t l_start, l_len;
    pid_t l_pid;
};
#define F_DUPFD 0
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC 1

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_ACCMODE 3
#define O_CREAT 0x40
#define O_EXCL 0x80
#define O_TRUNC 0x200
#define O_APPEND 0x400
#define O_NONBLOCK 0x800
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW 0x20000
#define O_CLOEXEC 0x80000
#define O_NOCTTY 0x100
#define O_SYNC 0x101000
#define O_DSYNC 0x1000

#define AT_FDCWD -100
#define AT_REMOVEDIR 0x200
#define AT_SYMLINK_FOLLOW 0x400
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EACCESS 0x200

#define FALLOC_FL_KEEP_SIZE TU_FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_PUNCH_HOLE TU_FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_ZERO_RANGE TU_FALLOC_FL_ZERO_RANGE

#define POSIX_FADV_NORMAL TU_FADV_NORMAL
#define POSIX_FADV_RANDOM TU_FADV_RANDOM
#define POSIX_FADV_SEQUENTIAL TU_FADV_SEQUENTIAL
#define POSIX_FADV_WILLNEED TU_FADV_WILLNEED
#define POSIX_FADV_DONTNEED TU_FADV_DONTNEED
#define POSIX_FADV_NOREUSE TU_FADV_NOREUSE

#ifdef __cplusplus
extern "C" {
#endif
int posix_fadvise(int, off_t, off_t, int);
int posix_fallocate(int, off_t, off_t);
/// File ranges use byte offsets. Returns -1 and sets errno on failure.
int fallocate(int fd, int mode, off_t offset, off_t length);
#ifdef __cplusplus
}
#endif
