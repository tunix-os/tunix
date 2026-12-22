// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/nic/e1000_queue.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main() {
    using Engine = raw_nic::E1000Queue;
    alignas(64) static uint8_t arena[tunix::e1000::arena_bytes]{};
    uint32_t registers[2048]{};
    Engine queue;
    queue.initialize(registers, arena);
    auto* tx = reinterpret_cast<Engine::Tx*>(arena + tunix::e1000::tx_table);
    auto* rx = reinterpret_cast<Engine::Rx*>(arena);
    assert(registers[0x818 / 4] == Engine::descriptors - 1 &&
           registers[0x1808 / 4] == Engine::descriptors * sizeof(Engine::Tx));
    for (unsigned i = 0; i < Engine::descriptors; ++i) {
        assert(tx[i].address == tunix::e1000::iova + tunix::e1000::tx_buffers + i * 2048);
        assert(rx[i].address == tunix::e1000::iova + tunix::e1000::rx_buffers + i * 2048);
    }
    uint8_t frame[1514]{};
    Engine::Result result{};
    unsigned head = 0, tail = 0;
    for (unsigned round = 0; round < 40; ++round) {
        for (unsigned i = 0; i < Engine::tx_capacity; ++i) {
            memset(frame, int(round * Engine::tx_capacity + i), sizeof(frame));
            assert(queue.submit(round * Engine::tx_capacity + i + 1, frame, sizeof(frame)));
            assert(tx[tail].length == sizeof(frame) && !tx[tail].status);
            assert(!memcmp(arena + tx[tail].address - 0x1000, frame, sizeof(frame)));
            tail = (tail + 1) % Engine::descriptors;
        }
        assert(queue.pending() == Engine::tx_capacity && !queue.submit(999, frame, sizeof(frame)));
        queue.flush();
        assert(registers[0x1818 / 4] == tail && !queue.reap(result));
        // Hardware sees independent payloads even with all four slots pending.
        for (unsigned i = 0; i < Engine::tx_capacity; ++i) {
            const auto slot = (head + i) % Engine::descriptors;
            for (unsigned j = 0; j < sizeof(frame); ++j)
                assert(arena[tx[slot].address - 0x1000 + j] ==
                       uint8_t(round * Engine::tx_capacity + i));
        }
        for (unsigned i = 0; i < Engine::tx_capacity; ++i) {
            tx[head].status = i == 3 ? 3 : 1; // DD plus an injected terminal TX error.
            assert(queue.reap(result) && result.request == round * Engine::tx_capacity + i + 1 &&
                   result.length == sizeof(frame) && result.error == (i == 3));
            head = (head + 1) % Engine::descriptors;
        }
        assert(!queue.pending() && !queue.reap(result));
    }
    assert(!queue.submit(0, frame, 60) && !queue.submit(1, frame, 59));
    assert(!queue.submit(1, frame, 1515));
    // A train owns both descriptors and every DMA slot until its data DD.
    // Malformed input must leave the next descriptor available.
    uint8_t train[8192]{};
    train[12] = 8;
    train[14] = 0x45;
    train[20] = 0x40;
    train[23] = 6;
    train[46] = 5 << 4;
    assert(!queue.submit(501, train, sizeof(train), 1400));
    train[47] = 0x18;
    assert(queue.submit(501, train, sizeof(train), 1400));
    const auto last = (head + 1) % Engine::descriptors;
    uint32_t context[4];
    memcpy(context, &tx[head], sizeof(context));
    assert(context[2] == (0x27000000u | (sizeof(train) - 54)) &&
           context[3] == ((1400u << 16) | (54u << 8)));
    assert(tx[last].command == 0x2f && tx[last].length == sizeof(train) && !queue.reap(result));
    tx[last].status = 1;
    assert(queue.reap(result) && result.request == 501 && result.length == sizeof(train) &&
           !result.error && !queue.pending());
    unsigned size = 0;
    assert(queue.receive(frame, size) == Engine::Receive::empty);
    for (unsigned i = 0; i < 3 * Engine::descriptors; ++i) {
        const auto slot = i % Engine::descriptors;
        memset(arena + tunix::e1000::rx_buffers + slot * 2048, int(i), sizeof(frame));
        rx[slot].length = sizeof(frame);
        rx[slot].status = 3;
        assert(queue.receive(frame, size) == Engine::Receive::frame && size == sizeof(frame));
        for (auto byte : frame)
            assert(byte == uint8_t(i));
        queue.flush();
        assert(!rx[slot].status && registers[0x818 / 4] == slot);
    }
    rx[0].length = 2048;
    rx[0].status = 3;
    assert(queue.receive(frame, size) == Engine::Receive::malformed && rx[0].status == 3);
    puts("PASS: e1000 queue independent TX buffers, pressure, wrap, errors and RX retirement");
}
