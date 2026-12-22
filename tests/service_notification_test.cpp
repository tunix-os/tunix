// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/notification.hpp"
#include <assert.h>
#include <atomic>
#include <poll.h>
#include <thread>
#include <stdio.h>

int main() {
    tunix::service::Notification event;
    assert(!event.initialize());
    assert(event.initialize() == EBUSY);
    assert(fcntl(event.reader(), F_GETFL) & O_NONBLOCK);
    assert(fcntl(event.writer(), F_GETFD) & FD_CLOEXEC);
    bool saturated;
    for (unsigned i = 0; i < 10000; ++i) {
        assert(!event.publish(saturated));
        assert(!saturated);
    }
    // A whole burst occupies one byte, not one pipe slot per completion.
    char bytes[8];
    assert(read(event.reader(), bytes, sizeof(bytes)) == 1);
    assert(!event.prepare_scan());
    assert(!event.publish(saturated));
    pollfd ready{event.reader(), POLLIN, 0};
    assert(poll(&ready, 1, 0) == 1);
    assert(!event.prepare_scan());

    // A saturated pipe is already a persistent wake obligation.
    char fill[256]{};
    while (write(event.writer(), fill, sizeof(fill)) > 0) {
    }
    assert(errno == EAGAIN);
    assert(!event.publish(saturated) && saturated);
    while (read(event.reader(), fill, sizeof(fill)) > 0) {
    }
    assert(!event.prepare_scan());

    // Exercise publication racing drain, queue scan and poll enrollment. Real
    // pipes and multiple producers make this independent of a model of poll.
    std::atomic<unsigned> completed{0};
    constexpr unsigned producers = 4, iterations = 20000;
    std::thread workers[producers];
    for (auto& worker : workers)
        worker = std::thread([&] {
            for (unsigned i = 0; i < iterations; ++i) {
                completed.fetch_add(1, std::memory_order_release);
                bool full;
                assert(!event.publish(full));
                if (!(i % 31))
                    std::this_thread::yield();
            }
        });
    for (;;) {
        assert(!event.prepare_scan());
        if (completed.load(std::memory_order_acquire) == producers * iterations)
            break;
        ready.revents = 0;
        assert(poll(&ready, 1, 5000) == 1);
        assert(ready.revents & POLLIN);
    }
    for (auto& worker : workers)
        worker.join();
    puts("PASS: service notification coalescing, saturation and concurrent poll enrollment");
}
