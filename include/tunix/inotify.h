// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
enum {
    TU_INOTIFY_INIT = 253,
    TU_INOTIFY_ADD_WATCH = 254,
    TU_INOTIFY_RM_WATCH = 255,
    TU_INOTIFY_INIT1 = 294,
    TU_INOTIFY_ADD_WATCH_AT = 593
};

/** VFS notification record, compatible with Linux's inotify UAPI.
 * Follow the 16-byte header with len bytes of zero-padded child name.
 * An event on the watched inode itself has no name. */
struct tunix_inotify_event {
    int32_t wd;      ///< Instance-local watch number, or -1 for queue overflow.
    uint32_t mask;   ///< TU_IN_* event flags.
    uint32_t cookie; ///< Nonzero for the two halves of a rename, otherwise zero.
    uint32_t len;    ///< Bytes after this header, including terminator and padding.
};

#define TU_IN_ACCESS 0x00000001u
#define TU_IN_MODIFY 0x00000002u
#define TU_IN_ATTRIB 0x00000004u
#define TU_IN_CLOSE_WRITE 0x00000008u
#define TU_IN_CLOSE_NOWRITE 0x00000010u
#define TU_IN_OPEN 0x00000020u
#define TU_IN_MOVED_FROM 0x00000040u
#define TU_IN_MOVED_TO 0x00000080u
#define TU_IN_CREATE 0x00000100u
#define TU_IN_DELETE 0x00000200u
#define TU_IN_DELETE_SELF 0x00000400u
#define TU_IN_MOVE_SELF 0x00000800u
#define TU_IN_ALL_EVENTS 0x00000fffu
#define TU_IN_UNMOUNT 0x00002000u
#define TU_IN_Q_OVERFLOW 0x00004000u
#define TU_IN_IGNORED 0x00008000u
#define TU_IN_ONLYDIR 0x01000000u
#define TU_IN_DONT_FOLLOW 0x02000000u
#define TU_IN_EXCL_UNLINK 0x04000000u
#define TU_IN_MASK_CREATE 0x10000000u
#define TU_IN_MASK_ADD 0x20000000u
#define TU_IN_ISDIR 0x40000000u
#define TU_IN_ONESHOT 0x80000000u
#define TU_INOTIFY_IOC_SETNEXTWD 0x40044900u

#ifdef __cplusplus
extern "C" {
#endif
/** Watch a path relative to a delegated directory. Capability mode requires
 * LOOKUP and READDIR on a concrete directory and a confined relative path.
 * Returns a positive watch descriptor or -1 with errno set. */
int tunix_inotify_add_watch_at(int fd, int dirfd, const char* path, uint32_t mask);
#ifdef __cplusplus
}
#endif
