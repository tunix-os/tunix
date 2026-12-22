// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/xattr.h>
#include <errno.h>
#include <tunix.h>
#include <fcntl.h>

namespace {
long attribute(int fd, const char* path, const char* name, const void* value, size_t bytes,
               unsigned op, int flags = 0) {
    if (flags && flags != XATTR_CREATE && flags != XATTR_REPLACE) {
        errno = EINVAL;
        return -1;
    }
    const auto result = tunix_syscall6(TU_XATTR, fd, reinterpret_cast<uintptr_t>(path),
                                       reinterpret_cast<uintptr_t>(name),
                                       reinterpret_cast<uintptr_t>(value), bytes, op | flags);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}
}

ssize_t getxattr(const char* path, const char* name, void* value, size_t size) {
    return attribute(AT_FDCWD, path, name, value, size, TU_XATTR_GET);
}

ssize_t lgetxattr(const char* path, const char* name, void* value, size_t size) {
    return attribute(AT_FDCWD, path, name, value, size, TU_XATTR_GET | TU_XATTR_NOFOLLOW);
}

ssize_t fgetxattr(int fd, const char* name, void* value, size_t size) {
    return attribute(fd, nullptr, name, value, size, TU_XATTR_GET | TU_XATTR_DESCRIPTOR);
}

ssize_t listxattr(const char* path, char* names, size_t size) {
    return attribute(AT_FDCWD, path, nullptr, names, size, TU_XATTR_LIST);
}

ssize_t llistxattr(const char* path, char* names, size_t size) {
    return attribute(AT_FDCWD, path, nullptr, names, size, TU_XATTR_LIST | TU_XATTR_NOFOLLOW);
}

ssize_t flistxattr(int fd, char* names, size_t size) {
    return attribute(fd, nullptr, nullptr, names, size, TU_XATTR_LIST | TU_XATTR_DESCRIPTOR);
}

int setxattr(const char* path, const char* name, const void* value, size_t size, int flags) {
    return attribute(AT_FDCWD, path, name, value, size, TU_XATTR_SET, flags);
}

int lsetxattr(const char* path, const char* name, const void* value, size_t size, int flags) {
    return attribute(AT_FDCWD, path, name, value, size, TU_XATTR_SET | TU_XATTR_NOFOLLOW, flags);
}

int fsetxattr(int fd, const char* name, const void* value, size_t size, int flags) {
    return attribute(fd, nullptr, name, value, size, TU_XATTR_SET | TU_XATTR_DESCRIPTOR, flags);
}

int removexattr(const char* path, const char* name) {
    return attribute(AT_FDCWD, path, name, nullptr, 0, TU_XATTR_REMOVE);
}

int lremovexattr(const char* path, const char* name) {
    return attribute(AT_FDCWD, path, name, nullptr, 0, TU_XATTR_REMOVE | TU_XATTR_NOFOLLOW);
}

int fremovexattr(int fd, const char* name) {
    return attribute(fd, nullptr, name, nullptr, 0, TU_XATTR_REMOVE | TU_XATTR_DESCRIPTOR);
}
