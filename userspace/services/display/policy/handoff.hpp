// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <tunix/display_inventory.h>
#include <tunix/seat.h>
#include <tunix/service.h>
#include <unistd.h>

namespace tunix::display::policy {
/** Serializes one physical seat's ownership. The control socket carries
 * acknowledgments only during a switch. Input and frame submissions use
 * separate endpoints between their producers and consumers. */
class Handoff {
public:
    Handoff(int scope, int channel) : gpu_(scope), control_(channel) {}

    bool expect(char expected) const {
        pollfd watch{control_, POLLIN, 0};
        auto milliseconds = []() -> int64_t {
            timespec now{};
            if (clock_gettime(CLOCK_MONOTONIC, &now))
                return -1;
            return int64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
        };
        const auto start = milliseconds();
        if (start < 0)
            return false;
        const auto deadline = start + 5000;
        for (auto now = start; now >= 0 && now < deadline; now = milliseconds()) {
            const int ready = poll(&watch, 1, int(deadline - now));
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready != 1)
                return false;
            char byte;
            const auto count = recv(control_, &byte, 1, MSG_DONTWAIT | MSG_TRUNC);
            if (count < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            // A VT switch may race the preview watchdog handshake.
            if (count == 1 && expected == 'p' && (byte == 'b' || byte == 'c'))
                continue;
            return count == 1 && byte == expected;
        }
        return false;
    }

    bool launch(pid_t child, bool prelogin = false) {
        child_ = child;
        int grants[2];
        return grant(grants, prelogin ? TU_SEAT_PREPARE_BOOT_VT : TU_SEAT_PREPARE) &&
               send(control_, grants, sizeof(grants), MSG_NOSIGNAL) == sizeof(grants) && commit();
    }

    // A lock borrows the already parked text seat. Only the original
    // handoff owes terminal-srv an eventual repaint.
    bool launch_unlock(pid_t child) {
        child_ = child;
        int grants[2];
        return grant(grants, TU_SEAT_PREPARE_UNLOCK, true) &&
               send(control_, grants, sizeof(grants), MSG_NOSIGNAL) == sizeof(grants) && commit();
    }

    bool suspend() {
        if (!visible_ || tunix_seat_control(TU_SEAT_PAUSE, 0) ||
            !submit({TU_SEAT_SUSPEND_OUTPUT, 0, -1, -1}) || !expect('p'))
            return false;
        visible_ = false;
        return true;
    }

    bool resume(bool from_lock) {
        int grants[2];
        return grant(grants, TU_SEAT_PREPARE, from_lock) &&
               submit({TU_SEAT_RESUME_OUTPUT, 0, grants[0], grants[1]}) && commit();
    }

    bool covered() const {
        return submit({TU_SEAT_LOCKED, 0, -1, -1});
    }

    bool toggle() {
        return visible_ ? suspend() && restore_text() : resume(false);
    }

    void recover_text() {
        text_route_pending_ = text_output_pending_ = true;
    }

    void stop_delivery() {
        if (text_route_pending_)
            tunix_seat_control(TU_SEAT_PAUSE, 0);
    }

    bool end_session() const {
        return submit({TU_SEAT_END_SESSION, 0, -1, -1});
    }

    bool visible() const {
        return visible_;
    }

    bool restore_text() {
        if (text_output_pending_) {
            if (tunix_rebind_display_terminal(gpu_))
                return false;
            text_output_pending_ = false;
        }
        if (text_route_pending_) {
            if (tunix_seat_control(TU_SEAT_TEXT, 0))
                return false;
            text_route_pending_ = false;
        }
        visible_ = false;
        return true;
    }

private:
    bool submit(const tunix_seat_transition& command) const {
        return send(control_, &command, sizeof(command), MSG_NOSIGNAL) == sizeof(command);
    }

    bool grant(int (&fds)[2], unsigned operation, bool text_parked = false) {
        if (tunix_seat_control(TU_SEAT_PAUSE, 0))
            return false;
        text_route_pending_ = true;
        // PARK can drop the terminal connection even on a retirement error.
        text_output_pending_ = true;
        if (!text_parked && tunix_park_display_terminal())
            return false;
        fds[1] = tunix_seat_control(operation, child_);
        if (fds[1] < 0)
            return false;
        fds[0] = tunix_delegate_display(gpu_, child_);
        return fds[0] >= 0;
    }

    bool commit() {
        if (!expect('r') || tunix_seat_control(TU_SEAT_ACTIVATE, child_))
            return false;
        visible_ = true;
        return true;
    }

    int gpu_, control_;
    pid_t child_ = -1;
    bool visible_ = false;
    bool text_route_pending_ = false, text_output_pending_ = false;
};
}
