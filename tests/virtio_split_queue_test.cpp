// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/virtio/split_queue.hpp"
#include <assert.h>
#include <stdio.h>
#include <initializer_list>

using Queue = tunix::virtio::SplitQueue;
constexpr unsigned depth = 8;
constexpr auto layout = tunix::virtio::RingLayout::for_depth(depth);

void complete(const Queue::Ring& ring, unsigned position, unsigned id, unsigned length) {
    ring.completed()[position].id = id;
    ring.completed()[position].length = length;
}

void boundaries() {
    alignas(16) uint8_t backing[layout.bytes]{};
    const Queue::Ring memory(backing, layout);
    Queue q;
    assert(!q.initialize(backing, sizeof(backing), depth, UINT64_MAX - 15, 16));
    assert(!q.initialize(backing, sizeof(backing) - 1, depth, 0x1000, 4096));
    assert(!q.initialize(backing, sizeof(backing), 7, 0x1000, 4096));
    assert(q.initialize(backing, sizeof(backing), depth, 0x1000, 0x10000, 65532));
    assert(!q.initialize(backing, sizeof(backing), depth, 0x1000, 0x10000));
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
    memory.used[0] = 1;
    assert(!q.needs_kick(before));
    memory.used[0] = 0;
    q.suppress_interrupts();
    assert(memory.available[0] == 1 && q.arm_interrupts());
    // Device completion order is unrelated to submission/descriptor order.
    for (unsigned i = 0; i < 8; ++i)
        complete(memory, (65532 + i) % 8, 7 - i, i & 1 ? 0u : 128u);
    memory.used[1] = 4;
    assert(!q.arm_interrupts());
    Queue::Completion c{};
    for (unsigned i = 0; i < 8; ++i) {
        assert(q.collect(c) == Queue::Result::completed);
        assert(c.cookie == 8 - i && c.slot == 7 - i);
    }
    assert(!q.live() && q.arm_interrupts() && q.collect(c) == Queue::Result::empty);
}

void commands() {
    for (bool invalid_tail : {false, true}) {
        alignas(16) uint8_t backing[layout.bytes]{};
        Queue::Ring ring(backing, layout);
        Queue q;
        assert(q.initialize(backing, sizeof(backing), depth, 0x1000, 4096));
        assert(!q.submit_command(2, 3, 0x1000, 64, 0x1020, 24, 1));
        assert(q.submit_command(2, 3, 0x1000, 64, 0x1040, 24, 1));
        assert(ring.available[2] == 2 && ring.descriptors[2].next == 3);
        assert(!q.submit(3, 0x1100, 32, false, 2));
        complete(ring, 0, invalid_tail ? 3 : 2, 24);
        ring.used[1] = 1;
        Queue::Completion c{};
        if (invalid_tail) {
            assert(q.collect(c) == Queue::Result::corrupt && q.live() == 1);
        } else {
            assert(q.collect(c) == Queue::Result::completed && c.cookie == 1);
            assert(q.submit_command(3, 2, 0x1000, 64, 0x1040, 24, 2));
        }
    }
}

void corruption() {
    for (unsigned problem = 0; problem < 5; ++problem) {
        alignas(16) uint8_t backing[layout.bytes]{};
        const Queue::Ring memory(backing, layout);
        Queue q;
        assert(q.initialize(backing, sizeof(backing), depth, 0x1000, 4096));
        assert(q.submit(0, 0x1000, 128, false, 1));
        assert(q.submit(1, 0x1100, 128, true, 2));
        complete(memory, 0, problem == 0 ? 8u : problem == 1 ? 2u : 0u, problem == 2 ? 1u : 0u);
        memory.used[1] = problem == 3 ? 3 : 1;
        Queue::Completion c{999, 999, 999, 999};
        if (problem == 4) {
            assert(q.collect(c) == Queue::Result::completed);
            complete(memory, 1, 0, 0); // Duplicate descriptor, not a fresh lease.
            memory.used[1] = 2;
            c = {999, 999, 999, 999};
        }
        assert(q.collect(c) == Queue::Result::corrupt && q.corrupt());
        assert(c.cookie == 999 && q.live() == (problem == 4 ? 1u : 2u));
        assert(!q.submit(2, 0x1200, 128, true, 3) && !q.arm_interrupts());
    }
}

int main() {
    boundaries();
    commands();
    corruption();
    puts(
        "virtio split queue: wrap, out-of-order completion, bounds and corrupt-lease retention passed");
}
