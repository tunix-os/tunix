// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::ext2::bitmap {
/** Find the first selected bit in [first, end), returning end when absent.
 * Bits are little-endian on disk. Every bitmap is a complete filesystem
 * block, so the last word can be read even for a short final group. */
inline unsigned find(const uint8_t* data, unsigned first, unsigned end, bool allocated) {
    const uint64_t flip = allocated ? 0 : UINT64_MAX;
    while (first < end) {
        const auto word_start = first & ~63u;
        uint64_t word;
        __builtin_memcpy(&word, data + word_start / 8, sizeof(word));
        word = (word ^ flip) & (UINT64_MAX << (first - word_start));
        if (word) {
            const auto bit = word_start + unsigned(__builtin_ctzll(word));
            return bit < end ? bit : end;
        }
        first = word_start + 64;
    }
    return end;
}

/** Change exactly [first, end) in private bitmap bytes. Callers check the
 * previous state, the group boundary and any reserved-zone exclusions first. */
inline void fill(uint8_t* data, unsigned first, unsigned end, bool allocated) {
    auto edge = [&](unsigned begin, unsigned n) {
        const auto mask = ((1u << n) - 1) << (begin % 8);
        auto& byte = data[begin / 8];
        byte = allocated ? byte | mask : byte & ~mask;
    };
    if (first % 8) {
        const auto n = end - first < 8 - first % 8 ? end - first : 8 - first % 8;
        edge(first, n);
        first += n;
    }
    const auto whole = (end - first) / 8;
    __builtin_memset(data + first / 8, allocated ? 0xff : 0, whole);
    first += whole * 8;
    if (first != end)
        edge(first, end - first);
}
}
