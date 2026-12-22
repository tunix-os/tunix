// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/nic/rtl8169/queue.hpp"
#include "../userspace/services/nic/rtl8169/firmware.hpp"
#include "../userspace/services/nic/rtl8169/device.hpp"
#include <array>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
using namespace tunix::rtl8169;

struct Patch {
    unsigned calls = 0, fail = 0;
    unsigned checks = 0, deadline = UINT32_MAX;

    bool patch_live() {
        return checks++ < deadline;
    }

    bool patch_read(bool, unsigned, uint16_t& value) {
        value = 0;
        return ++calls != fail;
    }

    bool patch_write(bool, unsigned, uint16_t) {
        return ++calls != fail;
    }

    bool delay_ms(unsigned) {
        return ++calls != fail;
    }
};

int main() {
    alignas(4096) static std::array<uint8_t, arena_bytes> memory;
    alignas(4096) uint8_t registers[4096]{};
    // Firmware MAC writes use byte offsets beyond the PHY's 5-bit register
    // numbers. Exercise the production MMIO adapter, not only the mock VM.
    raw_nic::rtl8169::Device mmio_patch(registers);
    assert(mmio_patch.patch_write(true, 31, 0x0f80));
    assert(mmio_patch.patch_write(true, 0x100, 0xabcd));
    assert(*reinterpret_cast<uint32_t*>(registers + 0xb0) ==
           (0x80000000u | (0xf900u << 15) | 0xabcd));
    assert(!mmio_patch.patch_write(false, 32, 0));
    memset(registers, 0, sizeof(registers));
    raw_nic::rtl8169::Queue q;
    assert(!q.initialize(registers, memory.data() + 1, memory.size()));
    assert(q.initialize(registers, memory.data(), memory.size()));
    assert(!q.initialize(registers, memory.data(), memory.size()));
    auto* rx = reinterpret_cast<Descriptor*>(memory.data() + rx_ring);
    auto* tx = reinterpret_cast<Descriptor*>(memory.data() + tx_ring);
    uint8_t packet[max_frame], received[max_frame + 16];
    for (unsigned i = 0; i < max_frame; ++i)
        packet[i] = uint8_t(i * 13);
    assert(!q.rx_ready() && !q.rx_ready(true));
    rx[0].command &= ~own;
    assert(q.rx_ready() && !q.rx_ready(true));
    rx[rx_descriptors - 1].command &= ~own;
    assert(q.rx_ready(true));
    rx[rx_descriptors - 1].command |= own;
    rx[0].command |= own;
    using Result = raw_nic::rtl8169::Queue::Result;
    Result result{};
    assert(!q.reap(result));
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < tx_descriptors; ++i)
            assert(q.submit(1 + round * tx_descriptors + i, packet, max_frame));
        assert(q.pending() == tx_descriptors && !q.submit(999, packet, 60));
        assert(!q.reap(result) && registers[0x38] == 0);
        q.flush();
        assert(registers[0x38] == 0x40);
        registers[0x38] = 0;
        q.flush();
        assert(registers[0x38] == 0);
        tx[1].command &= ~own;
        assert(!q.reap(result)); // Later completion cannot release the front.
        for (unsigned i = 0; i < tx_descriptors; ++i) {
            assert(tx[i].address == iova + tx_buffers + i * buffer_bytes);
            assert(!memcmp(memory.data() + tx_buffers + i * buffer_bytes, packet, max_frame));
            tx[i].command &= ~own;
            assert(q.reap(result) && result.request == 1 + round * tx_descriptors + i &&
                   result.length == max_frame);
        }
        assert(!q.pending());
        for (unsigned i = 0; i < rx_descriptors; ++i) {
            memcpy(memory.data() + rx_buffers + i * buffer_bytes, packet, max_frame);
            rx[i].command = (i == rx_descriptors - 1 ? ring_end : 0) | first_fragment |
                            last_fragment | (max_frame + 4);
            assert(q.rx_ready() && !q.rx_ready(true));
            memset(received, 0xcc, sizeof(received));
            unsigned length = 0;
            assert(q.receive(received, length) == raw_nic::rtl8169::Queue::Receive::frame);
            assert(length == max_frame && !memcmp(received, packet, length));
            assert(received[max_frame] == 0xcc && (rx[i].command & own));
            assert(!q.rx_ready() && !q.rx_ready(true));
        }
    }
    // Wire errors get dropped/rearmed, rather than taking down a driver service.
    rx[0].command = first_fragment | last_fragment | (1u << 21) | 64;
    unsigned length = 0;
    assert(q.receive(received, length) == raw_nic::rtl8169::Queue::Receive::empty &&
           (rx[0].command & own));
    assert(q.dropped() == 1);
    rx[1].address = UINT64_MAX;
    rx[1].command = first_fragment | last_fragment | 64;
    assert(q.receive(received, length) == raw_nic::rtl8169::Queue::Receive::malformed &&
           q.failed());

    std::ifstream input("third_party/rtl8169/rtl8168h-2.fw", std::ios::binary);
    std::vector<uint8_t> firmware{std::istreambuf_iterator<char>(input), {}};
    assert(firmware.size() == 976);
    raw_nic::rtl8169::Firmware program;
    assert(program.open(firmware.data(), firmware.size()));
    Patch patch;
    assert(program.run(patch) && patch.calls > 100);
    for (unsigned i = 1; i < 25; ++i) {
        Patch fail;
        fail.fail = i;
        assert(!program.run(fail) && fail.calls == i);
    }
    for (size_t i = 0; i < firmware.size(); ++i) {
        auto corrupt = firmware;
        corrupt[i] ^= 1;
        assert(!program.open(corrupt.data(), corrupt.size()));
    }
    assert(!program.open(nullptr, 976) && !program.open(firmware.data(), 44));
    auto invalid = firmware;
    invalid[128 + 3] = 0xf0;
    uint8_t sum = 0;
    for (auto b : invalid)
        sum += b;
    invalid[44] -= sum;
    assert(!program.open(invalid.data(), invalid.size()));
    // The instruction count and non-aligned start come from the header.
    constexpr unsigned start = 45, count = 20000;
    std::vector<uint8_t> large(start + count * 4);
    auto word = [&](size_t offset, uint32_t value) {
        for (unsigned byte = 0; byte < 4; ++byte)
            large[offset + byte] = value >> (byte * 8);
    };
    auto checksum = [&] {
        large[44] = 0;
        uint8_t total = 0;
        for (const auto byte : large)
            total += byte;
        large[44] = -total;
    };
    word(36, start);
    word(40, count);
    for (unsigned i = 0; i < count; ++i)
        word(start + i * 4, 0x10000000);       // DATA_OR 0.
    word(start + (count - 1) * 4, 0xe0001000); // Delay encoded by the firmware.
    checksum();
    assert(program.open(large.data(), large.size()));
    Patch extended;
    assert(program.run(extended) && extended.checks == count && extended.calls == 1);
    word(start, 0x30000000); // Zero-distance backward jump.
    checksum();
    assert(program.open(large.data(), large.size()));
    Patch timed;
    timed.deadline = 16;
    assert(!program.run(timed) && timed.checks == 17 && !timed.calls);
    puts(
        "PASS: Realtek ring wrap, ordered TX retirement, RX wire drops, corruption and bounded firmware");
}
