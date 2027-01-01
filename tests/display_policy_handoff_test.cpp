// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "kernel/proc/seat_offer.hpp"
#include "userspace/services/display/policy/handoff.hpp"

#include <cassert>
#include <cerrno>
#include <sys/socket.h>

namespace {
unsigned rebounds, text_attempts;
bool fail_park;
}

extern "C" int tunix_rebind_display_terminal(int) {
    return ++rebounds == 1 ? 0 : -1;
}

extern "C" int tunix_park_display_terminal() {
    return fail_park ? -1 : 0;
}

extern "C" int tunix_delegate_display(int, int32_t) {
    return 5;
}

extern "C" int tunix_seat_control(unsigned operation, int32_t) {
    if (operation == TU_SEAT_TEXT)
        return ++text_attempts == 1 ? -1 : 0;
    return operation == TU_SEAT_PREPARE ? 6 : 0;
}

int main() {
    kernel::user::SeatOffer offer{};
    const kernel::user::SeatEpoch first{5, 2};
    assert(offer.issue(2, first) && offer.issue(2, first));
    assert(!offer.redeem(2, first, 1, 90));  // Superseded ticket.
    assert(!offer.redeem(3, first, 2, 90));  // Exec.
    assert(!offer.redeem(2, {6, 2}, 2, 90)); // Foreground job changed.
    assert(!offer.redeem(2, {5, 4}, 2, 90)); // VT switched away and back.
    assert(offer.redeem(2, first, 2, 90));
    assert(!offer.redeem(2, first, 2, 90));
    assert(offer.admitted_image == 2 && offer.supervisor == 90);

    int channel[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) == 0);
    tunix::display::policy::Handoff session(3, channel[0]);
    assert(send(channel[1], "rr", 2, 0) == 2);
    assert(!session.expect('r'));
    assert(send(channel[1], "r", 1, 0) == 1);
    assert(session.launch(42));
    assert(session.visible());
    // A preview begun or cancelled while the VT switch was in transit
    // cannot substitute for the presenter's retirement acknowledgment.
    assert(send(channel[1], "b", 1, 0) == 1);
    assert(send(channel[1], "c", 1, 0) == 1);
    assert(send(channel[1], "p", 1, 0) == 1);
    assert(session.expect('p'));
    assert(send(channel[1], "c", 1, 0) == 1);
    assert(!session.expect('r'));
    session.stop_delivery();
    assert(!session.restore_text());
    assert(session.restore_text());
    assert(rebounds == 1 && text_attempts == 2 && !session.visible());

    // PARK can return a retirement error after dropping the terminal connection.
    fail_park = true;
    rebounds = 0;
    assert(!session.launch(43));
    assert(session.restore_text());
    assert(rebounds == 1);
    close(channel[0]);
    close(channel[1]);
}
