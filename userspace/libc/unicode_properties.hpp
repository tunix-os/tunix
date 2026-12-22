// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace tunix::unicode {
enum Property : unsigned {
    alphabetic = 1,
    uppercase = 2,
    lowercase = 4,
    space = 8,
    blank = 16,
    control = 32,
    printable = 64,
    zero_width = 128,
    double_width = 256
};

struct PropertyRange {
    unsigned first, last, flags;
};

struct CaseMapping {
    unsigned from, to;
};

#include "unicode_ctype_data.inc"

static inline unsigned unicode_properties(unsigned scalar, bool utf8) {
    if (scalar > 0x10ffff || !utf8)
        return 0;
    size_t first = 0, end = sizeof(properties) / sizeof(*properties);
    while (first < end) {
        const auto middle = first + (end - first) / 2;
        const auto& range = properties[middle];
        if (scalar < range.first)
            end = middle;
        else if (scalar > range.last)
            first = middle + 1;
        else
            return range.flags;
    }
    return 0;
}

static inline int column_width(unsigned c, bool utf8) {
    if (c < 128)
        return !c ? 0 : c - 32 < 95 ? 1 : -1;
    const auto flags = unicode_properties(c, utf8);
    if (!(flags & printable))
        return -1;
    if (flags & zero_width)
        return 0;
    return flags & double_width ? 2 : 1;
}
}
