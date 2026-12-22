// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

extern "C" char* realpath(const char* path, char* supplied) {
    if (!path) {
        errno = EINVAL;
        return nullptr;
    }
    if (!*path) {
        errno = ENOENT;
        return nullptr;
    }
    char pending[PATH_MAX], result[PATH_MAX], target[PATH_MAX];
    if (strlcpy(pending, path, sizeof(pending)) >= sizeof(pending)) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    if (*path == '/') {
        result[0] = '/';
        result[1] = 0;
    } else if (!getcwd(result, sizeof(result)))
        return nullptr;
    unsigned links = 0;
    size_t cursor = 0;
    while (pending[cursor]) {
        while (pending[cursor] == '/')
            ++cursor;
        if (!pending[cursor])
            break;
        const auto start = cursor;
        while (pending[cursor] && pending[cursor] != '/')
            ++cursor;
        const auto length = cursor - start;
        const auto parent = strlen(result);
        if (length == 1 && pending[start] == '.')
            continue;
        if (length == 2 && pending[start] == '.' && pending[start + 1] == '.') {
            auto* slash = strrchr(result, '/');
            slash[slash == result ? 1 : 0] = 0;
            continue;
        }
        size_t used = parent;
        if (used > 1)
            result[used++] = '/';
        if (length >= sizeof(result) - used) {
            errno = ENAMETOOLONG;
            return nullptr;
        }
        memcpy(result + used, pending + start, length);
        result[used + length] = 0;
        struct stat info;
        if (lstat(result, &info))
            return nullptr;
        if (S_ISLNK(info.st_mode)) {
            if (++links > 40) {
                errno = ELOOP;
                return nullptr;
            }
            const auto count = readlink(result, target, sizeof(target));
            if (count < 0)
                return nullptr;
            const auto suffix = strlen(pending + cursor);
            if (!count) {
                errno = ENOENT;
                return nullptr;
            }
            if (size_t(count) >= sizeof(target) - suffix) {
                errno = ENAMETOOLONG;
                return nullptr;
            }
            memcpy(target + count, pending + cursor, suffix + 1);
            memcpy(pending, target, size_t(count) + suffix + 1);
            if (target[0] == '/')
                result[1] = 0;
            else
                result[parent] = 0;
            cursor = 0;
        } else if (pending[cursor] && !S_ISDIR(info.st_mode)) {
            errno = ENOTDIR;
            return nullptr;
        }
    }
    // Even '.' and '/' must pass normal namespace and credential checks.
    struct stat info;
    if (stat(result, &info))
        return nullptr;
    auto* output = supplied ? supplied : static_cast<char*>(malloc(strlen(result) + 1));
    if (!output)
        return nullptr;
    strcpy(output, result);
    return output;
}
