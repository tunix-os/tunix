// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/terminal/pty_status.hpp"
#include <assert.h>
#include <barrier>
#include <thread>
#include <stdio.h>

int main() {
    tunix_pty_watch watch{};
    tunix_pty_status status{};
    terminal_service::PtyPublication publisher;
    assert(!publisher.update(watch, status, 1, 0));
    assert(status.readable == 1);
    assert(!publisher.update(watch, status, 0, 0)); // Silent transition with no observers.
    watch.waiters = 1;
    assert(publisher.update(watch, status, 1, 0)); // Same as an older kernel sample: MUST wake.
    assert(!publisher.update(watch, status, 1, 0));
    assert(publisher.update(watch, status, 1, 4)); // TOSTOP/control changes wake admission.

    constexpr unsigned iterations = 100000;
    std::barrier turn(2);
    bool notified = false, observed = false;
    auto producer = std::thread([&] {
        for (unsigned i = 0; i < iterations; ++i) {
            terminal_service::PtyPublication state;
            watch.waiters = 0;
            status.readable = 0;
            turn.arrive_and_wait();
            notified = state.update(watch, status, 1, 0);
            turn.arrive_and_wait();
            assert(notified || observed); // No missed enrollment/publication handshake.
            turn.arrive_and_wait();
        }
    });
    for (unsigned i = 0; i < iterations; ++i) {
        turn.arrive_and_wait();
        __atomic_add_fetch(&watch.waiters, 1u, __ATOMIC_SEQ_CST);
        observed = __atomic_load_n(&status.readable, __ATOMIC_ACQUIRE) != 0;
        turn.arrive_and_wait();
        turn.arrive_and_wait();
    }
    producer.join();
    puts("pty: status transitions and 100000 waiter/publication races passed");
}
