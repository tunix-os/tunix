// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "timings.hpp"

namespace tunix::display::edid {
/** Non-authoritative, persistent preference key. Do not include mode lists,
 * physical size or checksums, which can change on a virtual display resize.
 * Include optional display name and serial descriptors when available. */
inline uint64_t identity(const uint8_t* base) {
    Sink sink;
    if (!inspect(base, sink))
        return 0;
    uint64_t value = 14695981039346656037ull;
    auto append = [&](unsigned start, unsigned end) {
        for (auto i = start; i < end; ++i)
            value = (value ^ base[i]) * 1099511628211ull;
    };
    append(8, 18); // Manufacturer, product, serial and manufacture date.
    for (unsigned pos = 54; pos < 126; pos += 18)
        if (!base[pos] && !base[pos + 1] && !base[pos + 2] &&
            (base[pos + 3] == 0xfc || base[pos + 3] == 0xff))
            append(pos + 3, pos + 18);
    return value;
}
}
