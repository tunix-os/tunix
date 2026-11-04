#include "userspace/services/nic/e1000_queue.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main() {
    using Engine = raw_nic::E1000Queue;
    alignas(64) uint8_t arena[32768]{};
    uint32_t registers[2048]{};
    Engine queue;
    queue.initialize(registers, arena);
    auto* tx = reinterpret_cast<Engine::Tx*>(arena + 0x100);
    auto* rx = reinterpret_cast<Engine::Rx*>(arena);
    assert(registers[0x818 / 4] == 7 && registers[0x1808 / 4] == 128);
    for (unsigned i = 0; i < 8; ++i) {
        assert(tx[i].address == 0x7000 + (i % 4) * 2048);
        assert(rx[i].address == 0x3000 + i * 2048);
    }
    uint8_t frame[1514]{};
    Engine::Result result{};
    unsigned head = 0, tail = 0;
    for (unsigned round = 0; round < 40; ++round) {
        for (unsigned i = 0; i < 4; ++i) {
            memset(frame, int(round * 4 + i), sizeof(frame));
            assert(queue.submit(round * 4 + i + 1, frame, sizeof(frame)));
            assert(tx[tail].length == sizeof(frame) && !tx[tail].status);
            assert(!memcmp(arena + tx[tail].address - 0x1000, frame, sizeof(frame)));
            tail = (tail + 1) % 8;
        }
        assert(queue.pending() == 4 && !queue.submit(999, frame, sizeof(frame)));
        assert(registers[0x1818 / 4] == tail && !queue.reap(result));
        // Hardware sees independent payloads even with all four slots pending.
        for (unsigned i = 0; i < 4; ++i) {
            const auto slot = (head + i) % 8;
            for (unsigned j = 0; j < sizeof(frame); ++j)
                assert(arena[tx[slot].address - 0x1000 + j] == uint8_t(round * 4 + i));
        }
        for (unsigned i = 0; i < 4; ++i) {
            tx[head].status = i == 3 ? 3 : 1; // DD plus an injected terminal TX error.
            assert(queue.reap(result) && result.request == round * 4 + i + 1 &&
                   result.length == sizeof(frame) && result.error == (i == 3));
            head = (head + 1) % 8;
        }
        assert(!queue.pending() && !queue.reap(result));
    }
    assert(!queue.submit(0, frame, 60) && !queue.submit(1, frame, 59));
    assert(!queue.submit(1, frame, 1515));
    unsigned size = 0;
    assert(queue.receive(frame, size) == Engine::Receive::empty);
    for (unsigned i = 0; i < 24; ++i) {
        const auto slot = i % 8;
        memset(arena + 0x2000 + slot * 2048, int(i), sizeof(frame));
        rx[slot].length = sizeof(frame);
        rx[slot].status = 3;
        assert(queue.receive(frame, size) == Engine::Receive::frame && size == sizeof(frame));
        for (auto byte : frame)
            assert(byte == i);
        assert(!rx[slot].status && registers[0x818 / 4] == slot);
    }
    rx[0].length = 2048;
    rx[0].status = 3;
    assert(queue.receive(frame, size) == Engine::Receive::malformed && rx[0].status == 3);
    puts("PASS: e1000 queue independent TX buffers, pressure, wrap, errors and RX retirement");
}
