#include "userspace/services/nic/virtio/split_queue.hpp"
#include <assert.h>
#include <stdio.h>

using Queue = raw_nic::virtio::SplitQueue<8>;

void boundaries() {
    Queue::Memory memory{};
    Queue q;
    assert(!q.initialize(memory, UINT64_MAX - 15, 16));
    assert(q.initialize(memory, 0x1000, 0x10000, 65532));
    assert(!q.initialize(memory, 0x1000, 0x10000));
    assert(!q.submit(8, 0x1000, 1, true, 1));
    assert(!q.submit(0, 0xfff, 1, true, 1));
    assert(!q.submit(0, 0x11000, 1, true, 1));
    assert(!q.submit(0, 0x10fff, 2, true, 1));
    assert(!q.submit(0, 0x1000, 1, true, 0));
    assert(!q.submit(0, 0x1000, 0, true, 1));
    const auto before = q.published();
    for (unsigned i = 0; i < 8; ++i)
        assert(q.submit(i, 0x1000 + i * 128, 128, i & 1, i + 1));
    assert(q.published() == 4 && q.live() == 8 && q.needs_kick(before));
    assert(!q.submit(0, 0x1000, 1, true, 9));
    memory.used_flags = 1;
    assert(!q.needs_kick(before));
    memory.used_flags = 0;
    q.suppress_interrupts();
    assert(memory.available_flags == 1 && q.arm_interrupts());
    // Device completion order is unrelated to submission/descriptor order.
    for (unsigned i = 0; i < 8; ++i)
        memory.used[(65532 + i) % 8] = {7 - i, i & 1 ? 0u : 128u};
    memory.used_index = 4;
    assert(!q.arm_interrupts());
    Queue::Completion c{};
    for (unsigned i = 0; i < 8; ++i) {
        assert(q.collect(c) == Queue::Result::completed);
        assert(c.cookie == 8 - i && c.slot == 7 - i);
    }
    assert(!q.live() && q.arm_interrupts() && q.collect(c) == Queue::Result::empty);
}

void corruption() {
    for (unsigned problem = 0; problem < 5; ++problem) {
        Queue::Memory memory{};
        Queue q;
        assert(q.initialize(memory, 0x1000, 4096));
        assert(q.submit(0, 0x1000, 128, false, 1));
        assert(q.submit(1, 0x1100, 128, true, 2));
        memory.used[0] = {problem == 0 ? 8u : problem == 1 ? 2u : 0u, problem == 2 ? 1u : 0u};
        memory.used_index = problem == 3 ? 3 : 1;
        Queue::Completion c{999, 999, 999};
        if (problem == 4) {
            assert(q.collect(c) == Queue::Result::completed);
            memory.used[1] = {0, 0}; // Duplicate descriptor, not a fresh lease.
            memory.used_index = 2;
            c = {999, 999, 999};
        }
        assert(q.collect(c) == Queue::Result::corrupt && q.corrupt());
        assert(c.cookie == 999 && q.live() == (problem == 4 ? 1u : 2u));
        assert(!q.submit(2, 0x1200, 128, true, 3) && !q.arm_interrupts());
    }
}

int main() {
    boundaries();
    corruption();
    puts(
        "virtio split queue: wrap, out-of-order completion, bounds and corrupt-lease retention passed");
}
