// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/timer.hpp>
#include <kernel/clock.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>

// Queue tests use the production tree without an architectural event backend.
void kernel::timer::Timer::deliver(void*) {}

// Test the production intrusive tree independently of event hardware, then
// check fixed-point time conversion and remote-TSC admission bounds.
int main() {
    assert(kernel::clock::valid_tsc_sample(100, 105, 110, 20));
    assert(!kernel::clock::valid_tsc_sample(100, 99, 110, 20));
    assert(!kernel::clock::valid_tsc_sample(100, 111, 110, 20));
    assert(!kernel::clock::valid_tsc_sample(100, 105, 110, 5));
    assert(!kernel::clock::valid_tsc_sample(110, 105, 100, 20));
    using kernel::clock::TscQualification;
    TscQualification delayed;
    delayed.sample(true, 100, 110, 200, 20);
    assert(delayed.late == 1 && delayed.pending() && !delayed.qualified());
    for (unsigned i = 0; i < 32; ++i)
        delayed.sample(true, 100, 105, 110, 20);
    assert(delayed.qualified() && delayed.attempts == 33);
    TscQualification slow;
    while (slow.pending())
        slow.sample(true, 100, 110, 200, 20);
    assert(!slow.qualified() && slow.attempts == 128 && slow.late == 128);
    for (unsigned error = 0; error < 4; ++error) {
        TscQualification bad;
        bad.sample(error != 0, 100,
                   error == 1   ? 99
                   : error == 2 ? 201
                                : 110,
                   error == 3 ? 90 : 200, 20);
        assert(bad.rejected && !bad.pending() && !bad.qualified());
    }
    using namespace kernel::timer;
    Queue queue;
    std::vector<std::unique_ptr<Timer>> nodes;
    for (unsigned i = 0; i < 1024; ++i)
        nodes.emplace_back(new Timer(nullptr));
    uint32_t random = 0x17acba45;
    for (unsigned step = 0; step < 50000; ++step) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        auto& timer = *nodes[random % nodes.size()];
        if (timer.queue != nullptr)
            assert(queue.remove(timer));
        else {
            timer.deadline = random % 1000;
            assert(queue.insert(timer));
        }
        uint64_t earliest = UINT64_MAX;
        size_t count = 0;
        for (const auto& t : nodes)
            if (t->queue != nullptr) {
                ++count;
                if (t->deadline < earliest)
                    earliest = t->deadline;
            }
        assert(queue.size() == count);
        assert(!count ? !queue.first() : queue.first()->deadline == earliest);
        if (queue.first())
            assert(!queue.insert(*queue.first()));
    }
    uint64_t previous = 0;
    while (auto* t = queue.first()) {
        assert(t->deadline >= previous);
        previous = t->deadline;
        assert(queue.remove(*t));
    }
    for (unsigned i = nodes.size(); i < 65536; ++i)
        nodes.emplace_back(new Timer(nullptr));
    Queue other;
    for (auto& timer : nodes) {
        timer->deadline = UINT64_MAX; // Equal and terminal deadlines preserve distinct membership.
        assert(queue.insert(*timer));
        assert(!other.remove(*timer));
    }
    assert(queue.size() == 65536);
    for (auto& timer : nodes)
        assert(queue.remove(*timer));
    assert(!queue.first());
    kernel::clock::Scale scale;
    assert(!scale.initialize(0) && !scale.initialize(UINT64_MAX));
    for (auto hz : {3579545ull, 100000000ull, 3400000000ull}) {
        assert(scale.initialize(hz));
        const auto second = scale.ns(hz);
        assert(second <= 1000000000 && second >= 999990000);
        assert(scale.ns(hz * 86400) >= scale.ns(hz * 86399));
    }
    std::puts(
        "PASS: intrusive timer tree, cancellation, 65536 members and fixed-point clock conversion");
}
