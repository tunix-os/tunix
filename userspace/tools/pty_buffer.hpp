// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <unistd.h>
#include <errno.h>
#include <string.h>

/// One page of backpressure per direction. The PTY and terminal own the queues.
struct PtyBuffer {
    char data[4096];
    size_t begin = 0, end = 0;

    bool empty() const {
        return begin == end;
    }

    bool fill(int fd, bool& eof) {
        if (begin) {
            memmove(data, data + begin, end - begin);
            end -= begin;
            begin = 0;
        }
        const auto n = read(fd, data + end, sizeof(data) - end);
        if (n > 0)
            end += size_t(n);
        else if (!n || (n < 0 && errno == EIO))
            eof = true;
        else if (errno != EAGAIN && errno != EINTR)
            return false;
        return true;
    }

    bool flush(int fd) {
        const auto n = write(fd, data + begin, end - begin);
        if (n > 0) {
            begin += size_t(n);
            if (empty())
                begin = end = 0;
        } else if (n < 0 && errno != EAGAIN && errno != EINTR)
            return false;
        return true;
    }
};
