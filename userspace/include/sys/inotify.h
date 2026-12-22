// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <fcntl.h>
#include <tunix/inotify.h>

/** Read complete records from an inotify descriptor. Advance by sizeof(*event)
 * plus len. Rename partners share a nonzero cookie. IN_Q_OVERFLOW (wd == -1)
 * means the caller must rescan and reconcile its watches. */
struct inotify_event {
    int wd;          ///< Instance-local watch descriptor, or -1 for IN_Q_OVERFLOW.
    uint32_t mask;   ///< Event type and optional IN_ISDIR.
    uint32_t cookie; ///< Nonzero for paired moves.
    uint32_t len;    ///< Size of name in bytes, including padding.
    char name[];     ///< NUL-terminated child name when len is nonzero.
};

#define IN_ACCESS TU_IN_ACCESS
#define IN_MODIFY TU_IN_MODIFY
#define IN_ATTRIB TU_IN_ATTRIB
#define IN_CLOSE_WRITE TU_IN_CLOSE_WRITE
#define IN_CLOSE_NOWRITE TU_IN_CLOSE_NOWRITE
#define IN_OPEN TU_IN_OPEN
#define IN_MOVED_FROM TU_IN_MOVED_FROM
#define IN_MOVED_TO TU_IN_MOVED_TO
#define IN_CREATE TU_IN_CREATE
#define IN_DELETE TU_IN_DELETE
#define IN_DELETE_SELF TU_IN_DELETE_SELF
#define IN_MOVE_SELF TU_IN_MOVE_SELF
#define IN_ALL_EVENTS TU_IN_ALL_EVENTS
#define IN_UNMOUNT TU_IN_UNMOUNT
#define IN_Q_OVERFLOW TU_IN_Q_OVERFLOW
#define IN_IGNORED TU_IN_IGNORED
#define IN_ONLYDIR TU_IN_ONLYDIR
#define IN_DONT_FOLLOW TU_IN_DONT_FOLLOW
#define IN_EXCL_UNLINK TU_IN_EXCL_UNLINK
#define IN_MASK_CREATE TU_IN_MASK_CREATE
#define IN_MASK_ADD TU_IN_MASK_ADD
#define IN_ISDIR TU_IN_ISDIR
#define IN_ONESHOT TU_IN_ONESHOT
#define INOTIFY_IOC_SETNEXTWD TU_INOTIFY_IOC_SETNEXTWD
#define IN_CLOSE (IN_CLOSE_WRITE | IN_CLOSE_NOWRITE)
#define IN_MOVE (IN_MOVED_FROM | IN_MOVED_TO)
#define IN_NONBLOCK O_NONBLOCK
#define IN_CLOEXEC O_CLOEXEC

#ifdef __cplusplus
extern "C" {
#endif
/// Return a blocking, inheritable descriptor or -1 with errno set.
int inotify_init(void);
/// As above, with atomic IN_NONBLOCK and/or IN_CLOEXEC.
int inotify_init1(int flags);
/// Watch an inode. Replaces its mask on this instance unless IN_MASK_ADD or IN_MASK_CREATE is set.
int inotify_add_watch(int fd, const char* path, uint32_t mask);
/// Queue IN_IGNORED and retire wd. A retired watch fails with EINVAL.
int inotify_rm_watch(int fd, int wd);
#ifdef __cplusplus
}
#endif
