// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/execution_account.hpp>
#include <cassert>
#include <thread>
#include <atomic>

int main() {
    kernel::account::Execution value;
    uint64_t total;
    assert(value.read(10, total) && total == 0);
    value.begin(10);
    assert(value.read(20, total) && total == 10);
    value.end(30);
    assert(value.read(90, total) && total == 20);
    value.begin(100);
    assert(value.read(99, total) && total == 20);
    value.end(120);
    assert(value.read(130, total) && total == 40);
    using namespace kernel::account;
    Usage sum{10, 20};
    sum.add({30, 40});
    assert(!sum.overflow && sum.user == 40 && sum.kernel == 60);
    sum.add({UINT64_MAX, 0});
    assert(sum.overflow && sum.user == 40 && sum.kernel == 60);
    sum.add({0, 0});
    assert(sum.overflow); // Collection cannot erase an earlier overflow.
    Usage inherited;
    inherited.add(sum);
    assert(inherited.overflow);

    Timeline timeline;
    Times times;
    assert(timeline.read(100, times) && !times.user && !times.kernel);
    timeline.change(Mode::kernel, 0); // Timestamp zero is a valid active start.
    timeline.change(Mode::user, 10);
    auto interrupted = timeline.change(Mode::irq, 30);
    auto nested = timeline.change(Mode::irq, 35);
    timeline.change(nested, 40);
    timeline.change(interrupted, 45);
    assert(timeline.read(50, times) && times.user == 25 && times.kernel == 10 && times.irq == 15);
    timeline.change(Mode::inactive, 55);
    assert(timeline.read(1000, times) && times.user == 30 && times.kernel == 10 && times.irq == 15);
    timeline.change(Mode::kernel, 2000);
    assert(timeline.read(1999, times) && times.kernel == 10); // Stale remote sample.
    timeline.change(Mode::inactive, 2010);
    assert(timeline.read(3000, times) && times.kernel == 20);

    Timeline concurrent;
    std::atomic<bool> modes_done{false};
    std::thread mode_writer([&] {
        for (unsigned i = 0; i < 100000; ++i) {
            concurrent.change(Mode::user, i * 2);
            concurrent.change(Mode::kernel, i * 2 + 1);
            concurrent.change(Mode::inactive, i * 2 + 2);
        }
        modes_done = true;
    });
    while (!modes_done) {
        if (concurrent.read(0, times)) {
            assert(times.user == times.kernel || times.user == times.kernel + 1);
            assert(!times.irq && !times.idle);
        }
    }
    mode_writer.join();
    assert(concurrent.read(300000, times) && times.user == 100000 && times.kernel == 100000);

    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (unsigned i = 0; i < 100000; ++i) {
            value.begin(200 + 2 * i);
            value.end(201 + 2 * i);
        }
        done = true;
    });
    while (!done) {
        // No torn publication or unbounded reader retry under sustained writes.
        if (value.read(0, total))
            assert(total >= 40 && total <= 100040);
    }
    writer.join();
    assert(value.read(300000, total) && total == 100040);
}
