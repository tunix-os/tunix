// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../directional_event.hpp"
#include "../../libc/wait_internal.hpp"
#include <poll.h>
#include <time.h>

namespace tunix::display {
/** One renderer and one output owner per lane. Each peer may write only
 * its own notification page. The shared sequence signals publication; the
 * private expected sequence and surface token govern actual admission. */
class LaneEvent : public service::DirectionalEvent {
public:
    bool await(uint64_t sequence, int peer_fd, uint64_t deadline, bool* control = nullptr) {
        if (control)
            *control = false;
        for (;;) {
            capture();
            const auto observed = predicate();
            if (observed.expected >= sequence)
                return observed.expected == sequence;
            if (observed.expected != sequence - 1)
                return false;
            auto* word = reinterpret_cast<uint32_t*>(observed.address);
            sync::brief_wait(word, uint32_t(observed.expected));
            if (__atomic_load_n(reinterpret_cast<const uint64_t*>(word), __ATOMIC_ACQUIRE) !=
                observed.expected)
                continue;
            if (arm())
                return false;
            pollfd peer{peer_fd, POLLIN, 0};
            tunix_event_wait request{1,
                                     sizeof(request),
                                     observed.address,
                                     observed.expected,
                                     uintptr_t(&peer),
                                     1,
                                     0,
                                     deadline,
                                     0,
                                     0};
            const int result = tunix_wait_events(&request);
            disarm();
            if (result < 0 && errno == EINTR)
                continue;
            // The peer can close just after its final publication. Always
            // consume an already visible completion before reporting closure.
            if (__atomic_load_n(reinterpret_cast<const uint64_t*>(word), __ATOMIC_ACQUIRE) ==
                sequence)
                return true;
            if (result > 0 && control && (peer.revents & POLLIN)) {
                *control = true;
                return false;
            }
            if (result != 0 || !request.event_ready)
                return false;
            timespec now{};
            if (clock_gettime(CLOCK_MONOTONIC, &now) ||
                uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec >= deadline)
                return false;
        }
    }
};
}
