// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <sys/socket.h>
#include <tunix/input_service.h>
#include <tunix/seat.h>
#include <unistd.h>

namespace input {
/** One trusted input producer. The kernel issues a new, transmit-only
 * descriptor at the output handoff. Pending reports never cross epochs. */
struct SeatLink {
    tunix_graphical_seat route{0, 0, 0, TU_SEAT_TERMINAL, 0};
    tunix_seat_event pending[TU_SEAT_PACKET_EVENTS];
    unsigned count = 0;
#if TUNIX_KEY_LATENCY_PROFILE
    uint64_t traces[TU_SEAT_PACKET_EVENTS];
#endif
    bool resync = false;

    bool text() const {
        return route.fd == TU_SEAT_TERMINAL;
    }

    bool active() const {
        return route.fd >= 0;
    }

    bool observe(tunix_input_wait& wait) {
        tunix_graphical_seat next{route.generation, 0, 0, 0, 0};
        if (tunix_input_service(TU_INPUT_GRAPHICAL_SEAT, &next))
            return false;
        wait.sequence = next.input_sequence;
        if (next.fd != TU_SEAT_RETAIN) {
            discard();
            route = next;
        }
        return true;
    }

    void discard() {
        if (active())
            close(route.fd);
        route.fd = TU_SEAT_BLOCKED;
        count = 0;
        resync = true;
    }

    void flush() {
        if (!active() || !count)
            return;
        const size_t bytes = count * sizeof(pending[0]);
#if TUNIX_KEY_LATENCY_PROFILE
        for (unsigned i = 0; i < count; ++i)
            if (traces[i])
                tunix_input_service(TU_INPUT_TRACE_SEAT_SEND, reinterpret_cast<void*>(traces[i]));
#endif
        if (send(route.fd, pending, bytes, MSG_NOSIGNAL | MSG_DONTWAIT) != ssize_t(bytes)) {
            if (errno != EAGAIN && errno != EINTR) {
                discard();
                return;
            }
            resync = true;
        }
        count = 0;
    }

    void emit(uint32_t kind, uint32_t time, int32_t a = 0, int32_t b = 0, uint64_t trace = 0) {
        if (!active())
            return;
        if (resync && kind != TU_SEAT_RESET) {
#if TUNIX_KEY_LATENCY_PROFILE
            traces[count] = 0;
#endif
            pending[count++] = {TU_SEAT_RESET, time, 0, 0};
        }
        resync = false;
#if TUNIX_KEY_LATENCY_PROFILE
        traces[count] = trace;
#else
        (void)trace;
#endif
        pending[count++] = {kind, time, a, b};
        if (count == TU_SEAT_PACKET_EVENTS)
            flush();
    }
};
}
