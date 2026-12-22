// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/fstab.hpp>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace tunix::fstab {
/** Owns the decoded text and borrowed rows for one boot or command invocation. */
struct TableFile {
    char* text = nullptr;
    Table table;

    ~TableFile() {
        free(text);
    }

    bool load(const char* path, bool optional) {
        const int fd = open(path, O_RDONLY);
        if (fd < 0)
            return optional && errno == ENOENT;
        return read_fd(fd, path);
    }

    bool read_fd(int fd, const char* path) {
        size_t capacity = 0, used = 0;
        for (;;) {
            if (used == capacity) {
                const auto next = capacity ? capacity * 2 : 4096;
                auto* bigger =
                    next > capacity ? static_cast<char*>(realloc(text, next + 1)) : nullptr;
                if (!bigger) {
                    close(fd);
                    errno = ENOMEM;
                    return false;
                }
                text = bigger;
                capacity = next;
            }
            const auto count = read(fd, text + used, capacity - used);
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                const int error = errno;
                close(fd);
                errno = error;
                return false;
            }
            if (!count)
                break;
            used += size_t(count);
        }
        close(fd);
        text[used] = 0;
        if (memchr(text, 0, used)) {
            errno = EINVAL;
            return false;
        }
        if (!parse(text, table)) {
            if (table.error_line) {
                fprintf(stderr, "%s:%zu: invalid fstab entry/options\n", path, table.error_line);
                errno = EINVAL;
            } else
                errno = ENOMEM;
            return false;
        }
        return true;
    }
};
} // namespace tunix::fstab
