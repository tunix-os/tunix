// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/deferred.hpp>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>
using namespace kernel::irq;

void callback(void*) {}

// The container is tested without IRQ wrappers: callers provide serialization.
// Randomized submit/remove/take operations check FIFO and ownership invariants.
int main() {
    DeferredQueue queue, other;
    DeferredWork invalid(nullptr), a(callback), b(callback);
    assert(queue.enqueue(invalid) == Submit::invalid);
    assert(!queue.take());
    assert(queue.enqueue(a) == Submit::queued);
    assert(queue.enqueue(a) == Submit::coalesced);
    assert(other.enqueue(a) == Submit::invalid);
    assert(queue.enqueue(b) == Submit::queued);
    assert(queue.high_water() == 2 && queue.pending() == 2);
    assert(queue.take() == &a && queue.take() == &b && !queue.take());
    assert(a.executing() && b.executing());
    queue.complete(a);
    queue.complete(b);
    assert(!a.executing() && !b.executing());
    assert(queue.enqueue(a) == Submit::queued && queue.enqueue(b) == Submit::queued);
    assert(queue.remove(a) && !queue.remove(a) && queue.pending() == 1);
    assert(queue.remove(b) && !queue.take());
    assert(other.enqueue(a) == Submit::queued && other.take() == &a);
    // Reference FIFO across many coalesced submissions, takes and requeues.
    std::vector<std::unique_ptr<DeferredWork>> nodes;
    for (unsigned i = 0; i < 128; ++i)
        nodes.emplace_back(new DeferredWork(callback));
    std::deque<DeferredWork*> expected;
    uint32_t random = 0x12345678;
    for (unsigned i = 0; i < 20000; ++i) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        if (random & 1) {
            auto* node = nodes[(random >> 8) % nodes.size()].get();
            bool present = false;
            for (auto* queued : expected)
                present |= queued == node;
            assert(queue.enqueue(*node) == (present ? Submit::coalesced : Submit::queued));
            if (!present)
                expected.push_back(node);
        } else {
            assert(queue.take() == (expected.empty() ? nullptr : expected.front()));
            if (!expected.empty())
                expected.pop_front();
        }
        assert(queue.pending() == expected.size());
    }
    while (!expected.empty()) {
        assert(queue.take() == expected.front());
        expected.pop_front();
    }
    assert(!queue.take());
    std::puts("PASS: deferred FIFO, coalescing, ownership and randomized requeue");
}
