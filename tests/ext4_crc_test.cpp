// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext4.hpp>
#include <cassert>
#include <cstdio>
#include <random>
#include <sys/mman.h>
#include <unistd.h>

using kernel::ext4::crc;

// A byte oracle independent of the hardware instruction and stream joins.
static uint32_t append(uint32_t state, uint8_t byte) {
    state ^= byte;
    for (unsigned i = 0; i < 8; ++i)
        state = (state >> 1) ^ (state & 1 ? 0x82f63b78u : 0u);
    return state;
}

int main() {
    assert(crc(17, nullptr, 0) == 17);
    assert(~crc(~0u, "123456789", 9) == 0xe3069283u);
    const size_t page = sysconf(_SC_PAGESIZE);
    const size_t size = page * 3;
    auto* data = static_cast<uint8_t*>(
        mmap(nullptr, size + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(data != MAP_FAILED && !mprotect(data + size, page, PROT_NONE));
    std::mt19937 random(0x4a424432);
    for (size_t i = 0; i < size; ++i)
        data[i] = uint8_t(random());

    // Every prefix, unaligned starts and seeds, including multiple joins.
    for (unsigned offset = 0; offset < 8; ++offset) {
        const uint32_t seed = random();
        auto expected = seed;
        for (size_t n = 1; n <= size - offset; ++n) {
            expected = append(expected, data[offset + n - 1]);
            assert(crc(seed, data + offset, n) == expected);
        }
    }
    // JBD2 seeds a payload with the sequence. Vary both the split and the
    // tail alignment at a guard page to catch stray loads beyond the end.
    for (size_t n = 1; n <= page; ++n) {
        const auto* p = data + size - n;
        const auto first = random() % n;
        const uint32_t seed = random();
        assert(crc(seed, p, n) == crc(crc(seed, p, first), p + first, n - first));
        kernel::ext4::CrcStream streams[3]{{p, seed}, {data + 1, ~seed}, {data + page, 0}};
        kernel::ext4::crc_three(streams, n);
        assert(streams[0].state == crc(seed, p, n));
        assert(streams[1].state == crc(~seed, data + 1, n));
        assert(streams[2].state == crc(0, data + page, n));
    }
    assert(!munmap(data, size + page));
    puts("PASS: ext4/JBD2 seeded CRC32C, unaligned spans, partial tails and continuation");
}
