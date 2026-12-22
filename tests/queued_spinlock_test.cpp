// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/queued_spinlock.hpp>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

namespace kernel::preempt {
thread_local unsigned nesting;

void disable() {
    ++nesting;
}

void enable() {
    assert(nesting);
    --nesting;
}
}

int main() {
    using Lock = kernel::QueuedSpinLock;
    Lock lock;
    Lock::Node nodes[16];
    unsigned order[2]{}, used = 0;
    lock.lock(nodes[0]);
    auto contender = [&](unsigned cpu) {
        bool contended = false;
        lock.lock(nodes[cpu], &contended);
        assert(contended && kernel::preempt::nesting == 1);
        order[used++] = cpu;
        lock.unlock(nodes[cpu]);
        assert(!kernel::preempt::nesting);
    };
    std::thread first(contender, 1);
    while (!__atomic_load_n(&nodes[0].next, __ATOMIC_ACQUIRE))
        std::this_thread::yield();
    std::thread second(contender, 2);
    while (!__atomic_load_n(&nodes[1].next, __ATOMIC_ACQUIRE))
        std::this_thread::yield();
    lock.unlock(nodes[0]);
    first.join();
    second.join();
    assert(used == 2 && order[0] == 1 && order[1] == 2);

    uint64_t protected_count = 0;
    std::atomic<unsigned> ready{0};
    std::vector<std::thread> workers;
    for (unsigned cpu = 0; cpu < 16; ++cpu)
        workers.emplace_back([&, cpu] {
            ready.fetch_add(1);
            while (ready.load() != 16)
                std::this_thread::yield();
            for (unsigned round = 0; round < 10000; ++round) {
                lock.lock(nodes[cpu]);
                assert(kernel::preempt::nesting == 1);
                ++protected_count;
                lock.unlock(nodes[cpu]);
                assert(!kernel::preempt::nesting);
            }
        });
    for (auto& worker : workers)
        worker.join();
    assert(protected_count == 160000 && !kernel::preempt::nesting);
    puts("Queued lock: ordered handoff, mutual exclusion, node reuse and balanced pinning passed");
}
