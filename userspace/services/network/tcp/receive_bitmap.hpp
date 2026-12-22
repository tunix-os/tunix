// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <string.h>

namespace network::tcp {
/** Word scans over private presence bits. Read only complete allocated bytes,
 * including tiny standalone rings; mask both partial ends before bit operations.
 * Native baseline compilation uses POPCNT and BMI bit scans here. */
struct ReceiveBitmap {
    struct Word {
        uint64_t value, mask;
        unsigned leading, count;
    };

    static Word word(const uint8_t* bits, unsigned capacity, unsigned offset, unsigned count) {
        const unsigned base = offset & ~63u, leading = offset % 64;
        const unsigned bytes = capacity - base < 64 ? (capacity - base) / 8 : 8;
        uint64_t value = 0;
        // Explicit builtin keeps these tiny checked loads inline even in the
        // freestanding build; bulk payload copies still use libc dispatch.
        __builtin_memcpy(&value, bits + base / 8, bytes);
        const unsigned span = count < 64 - leading ? count : 64 - leading;
        uint64_t mask = UINT64_MAX << leading;
        if (span < 64 - leading)
            mask &= UINT64_MAX >> (64 - leading - span);
        return {value, mask, leading, span};
    }

    /// Distance to the next matching bit, or count when no bit matches.
    static unsigned find(const uint8_t* bits, unsigned capacity, unsigned offset, unsigned count,
                         bool present) {
        unsigned scanned = 0;
        while (scanned < count) {
            const auto w = word(bits, capacity, offset + scanned, count - scanned);
            const auto candidates = (present ? w.value : ~w.value) & w.mask;
            if (candidates)
                return scanned + unsigned(__builtin_ctzll(candidates)) - w.leading;
            scanned += w.count;
        }
        return count;
    }

    static unsigned count(const uint8_t* bits, unsigned capacity, unsigned offset, unsigned size) {
        unsigned scanned = 0, result = 0;
        while (scanned < size) {
            const auto w = word(bits, capacity, offset + scanned, size - scanned);
            result += unsigned(__builtin_popcountll(w.value & w.mask));
            scanned += w.count;
        }
        return result;
    }
};
}
