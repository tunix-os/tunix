// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <stdio.h>
#include <tunix/render.h>
#include <tunix/render_selection.h>
#include <unistd.h>

namespace {
/** Synchronous client for the init graphics fixtures. Calls run in a
 * disposable unprivileged child, including when the reply carries an FD. */
struct RenderProbe {
    int fd;
    uint64_t sequence{};

    template <class Packet>
    tunix_render_completion exchange(Packet request, int leaf = -1, int* exported = nullptr) {
        request.sequence = ++sequence;
        tunix_render_completion ack{};
        if (tunix_render_exchange(fd, &request, sizeof(request), leaf, &ack, exported)) {
            dprintf(2, "GPU render op %u seq %llu errno %d\n", request.operation,
                    (unsigned long long)sequence, errno);
            _exit(8);
        }
        return ack;
    }

    template <class Packet>
    unsigned operator()(Packet request, int leaf = -1, int* exported = nullptr,
                        int expected = 0) {
        const auto ack = exchange(request, leaf, exported);
        if (ack.error != unsigned(expected)) {
            dprintf(2, "GPU render op %u seq %llu error %u expected %d\n", request.operation,
                    (unsigned long long)sequence, ack.error, expected);
            _exit(8);
        }
        return ack.name;
    }
};
}
