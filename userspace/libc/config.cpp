// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

namespace {
long path_limit(int name) {
    switch (name) {
    case _PC_NAME_MAX:
        return NAME_MAX;
    case _PC_PATH_MAX:
        return PATH_MAX;
    case _PC_NO_TRUNC:
        return 1;
    case _PC_CHOWN_RESTRICTED:
        return 1;
    case _PC_PIPE_BUF:
        return PIPE_BUF;
    case _PC_LINK_MAX:
    case _PC_SYMLINK_MAX:
        return -1; // Backend-dependent limits are not published by stat yet.
    default:
        errno = EINVAL;
        return -1;
    }
}
}

extern "C" long pathconf(const char* path, int name) {
    struct stat info;
    if (stat(path, &info))
        return -1;
    return path_limit(name);
}

extern "C" long fpathconf(int fd, int name) {
    struct stat info;
    if (fstat(fd, &info))
        return -1;
    return path_limit(name);
}
