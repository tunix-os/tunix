#pragma once

#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <tunix/display_inventory.h>
#include <tunix/seat.h>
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
        int result;
        do {
            result = poll(&watch, 1, 5000);
        } while (result < 0 && errno == EINTR);
        char byte;
        return result == 1 && read(control_, &byte, 1) == 1 && byte == expected;
    }

    bool launch(pid_t child) {
        child_ = child;
        int grants[2];
        return grant(grants) && send(control_, grants, sizeof(grants), MSG_NOSIGNAL) == sizeof(grants) &&
               commit();
    }

    bool toggle() {
        if (visible_) {
            if (tunix_seat_control(TU_SEAT_PAUSE, 0))
                return false;
            const tunix_seat_transition command{TU_SEAT_SUSPEND_OUTPUT, 0, -1, -1};
            if (!submit(command) || !expect('p'))
                return false;
            visible_ = false;
            return restore_text();
        }

        int grants[2];
        if (!grant(grants))
            return false;
        const tunix_seat_transition command{TU_SEAT_RESUME_OUTPUT, 0, grants[0], grants[1]};
        return submit(command) && commit();
    }

    void stop_delivery() {
        if (parked_)
            tunix_seat_control(TU_SEAT_PAUSE, 0);
    }

    bool end_session() const {
        return submit({TU_SEAT_END_SESSION, 0, -1, -1});
    }

    bool visible() const { return visible_; }

    bool restore_text() {
        if (!parked_)
            return true;
        if (tunix_rebind_display_terminal(gpu_) || tunix_seat_control(TU_SEAT_TEXT, 0))
            return false;
        parked_ = false;
        return true;
    }

private:
    bool submit(const tunix_seat_transition& command) const {
        return send(control_, &command, sizeof(command), MSG_NOSIGNAL) == sizeof(command);
    }

    bool grant(int (&fds)[2]) {
        if (tunix_seat_control(TU_SEAT_PAUSE, 0))
            return false;
        parked_ = true;
        if (tunix_park_display_terminal())
            return false;
        fds[1] = tunix_seat_control(TU_SEAT_PREPARE, child_);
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
    bool visible_ = false, parked_ = false;
};
}
