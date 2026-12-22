// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext_bitmap.hpp>
#include <kernel/ext4.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>

using namespace kernel;

// Compare the word-at-a-time scan to a byte oracle. Include unaligned
// starts, an incomplete final word and empty or completely full groups.
static void maps() {
    std::mt19937 rng(0x4d42414c);
    for (unsigned bytes : {1024, 2048, 4096}) {
        uint8_t bits[4096]{}, expected[4096]{};
        for (unsigned i = 0; i < 4096; ++i) {
            const auto first = unsigned(rng() % (bytes * 8 + 1));
            const auto end = first + unsigned(rng() % (bytes * 8 + 1 - first));
            for (bool wanted : {false, true}) {
                auto bit = first;
                while (bit < end && bool(expected[bit / 8] & (1u << (bit % 8))) != wanted)
                    ++bit;
                assert(ext2::bitmap::find(bits, first, end, wanted) == bit);
            }
            const bool set = rng() & 1;
            for (auto bit = first; bit < end; ++bit) {
                auto& byte = expected[bit / 8];
                const auto mask = 1u << (bit % 8);
                byte = set ? byte | mask : byte & ~mask;
            }
            ext2::bitmap::fill(bits, first, end, set);
            assert(!memcmp(bits, expected, sizeof(bits)));
        }
    }
}

static void locality() {
    ext4::Placement placement;
    assert(placement.prepare(8, 3) && !placement.active());
    assert(placement.prepare(29, 3) && placement.active());
    // Three full flexes and a shorter final one. The shortened flex cannot
    // offer average free bytes. Break ties by name, excluding the collision bit.
    for (unsigned n = 0; n < 29; ++n)
        placement.add({placement.index(n), 128, 64, 0});
    auto start = [&](unsigned parent, bool top, unsigned hash) {
        return placement.start(parent, top, hash, 256, 128);
    };
    assert(start(0, true, 2) == 8);
    assert(start(0, true, 6) == 0);
    placement.add({1, -1, -1, 1});
    assert(start(0, true, 2) == 16);
    assert(start(9, false, 0) == 8);
    placement.add({1, -1023, -511, 0});
    assert(start(9, false, 0) == 16);
    placement.add({1, 1024, 512, -1});
    assert(start(0, true, 2) == 8);
    assert(placement.prepare(0, 0) && !placement.active());
}

int main() {
    maps();
    locality();
    puts("PASS: ext bitmap scan/fill, flex locality and directory spreading");
}
