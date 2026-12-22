// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/mman.h>
#include <errno.h>
#include <tunix/exec_limits.h>

namespace tunix::libc {
// The exec family may run in a signal handler or post-fork child. An anonymous
// mapping for long vectors avoids allocator locks and unbounded stack frames.
struct ExecVector {
    char* local[32];
    char** data = local;
    size_t mapped = 0;

    bool prepare(size_t slots) {
        if (slots > TU_ARG_MAX / sizeof(char*) + 3) {
            errno = E2BIG;
            return false;
        }
        if (slots <= sizeof(local) / sizeof(*local))
            return true;
        auto* mapping = mmap(nullptr, slots * sizeof(char*), PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            return false;
        data = static_cast<char**>(mapping);
        mapped = slots * sizeof(char*);
        return true;
    }

    ~ExecVector() {
        if (mapped) {
            const int saved = errno;
            munmap(data, mapped);
            errno = saved;
        }
    }
};
}
