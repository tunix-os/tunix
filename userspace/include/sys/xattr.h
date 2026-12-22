// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>
#include <tunix/xattr.h>

#define XATTR_CREATE TU_XATTR_CREATE
#define XATTR_REPLACE TU_XATTR_REPLACE

#ifdef __cplusplus
extern "C" {
#endif

/** Read a user.* value, or query its size with size zero. A short buffer
 * returns -1 with errno ERANGE. Missing names return ENODATA. */
ssize_t getxattr(const char* path, const char* name, void* value, size_t size);
ssize_t lgetxattr(const char* path, const char* name, void* value, size_t size);
ssize_t fgetxattr(int fd, const char* name, void* value, size_t size);

/** List accessible user.* names in bytes, including each NUL separator.
 * A zero-size query is a snapshot. Retry on ERANGE if the list grows. */
ssize_t listxattr(const char* path, char* names, size_t size);
ssize_t llistxattr(const char* path, char* names, size_t size);
ssize_t flistxattr(int fd, char* names, size_t size);

/** Store binary data. Flags are zero, XATTR_CREATE or XATTR_REPLACE.
 * Returns zero on success or -1 with errno. Use sys/acl.h for permissions. */
int setxattr(const char* path, const char* name, const void* value, size_t size, int flags);
int lsetxattr(const char* path, const char* name, const void* value, size_t size, int flags);
int fsetxattr(int fd, const char* name, const void* value, size_t size, int flags);

/** Remove a name. Returns zero on success or -1 with errno. The l-prefixed
 * variants leave a final symlink unresolved. The f variants use an open fd. */
int removexattr(const char* path, const char* name);
int lremovexattr(const char* path, const char* name);
int fremovexattr(int fd, const char* name);

#ifdef __cplusplus
}
#endif
