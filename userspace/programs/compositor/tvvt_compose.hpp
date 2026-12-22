// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// Canonical Latin composition pairs from the Unicode Character Database.
// Both strings such as U+00E9 and U+0065 U+0301 occupy one terminal cell.
inline uint32_t compose_latin(uint32_t base, uint32_t mark) {
    static constexpr struct Pair {
        uint32_t base, mark, composed;
    } pairs[]{

#include "tvvt_latin_composition.inc"
    };
    unsigned first = 0, last = sizeof(pairs) / sizeof(*pairs);
    while (first < last) {
        unsigned mid = first + (last - first) / 2;
        const auto& pair = pairs[mid];
        if (pair.base < base || (pair.base == base && pair.mark < mark))
            first = mid + 1;
        else if (pair.base == base && pair.mark == mark)
            return pair.composed;
        else
            last = mid;
    }
    return 0;
}
