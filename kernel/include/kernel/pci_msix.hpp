// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::pci::message_table {
struct Bar {
    uint64_t bytes{};
    bool memory{};
    uint64_t base{}; ///< Address of the retained claim. Never decoded from a client request.
};

struct Region {
    uint32_t offset{}, bytes{};
    uint8_t bar{};
};

inline uint32_t little(const uint8_t* p, unsigned count) {
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i)
        value |= uint32_t(p[i]) << (8 * i);
    return value;
}

inline bool overlap(Region a, Region b) {
    return a.bar == b.bar && uint64_t(a.offset) < uint64_t(b.offset) + b.bytes &&
           uint64_t(b.offset) < uint64_t(a.offset) + a.bytes;
}

/** Decode a PCI MSI-X capability against complete, previously acquired BARs.
 * Config ownership and IRQ allocation belong to the caller. */
inline bool decode(const uint8_t (&config)[256], unsigned offset, const Bar (&bars)[6],
                   uint16_t& vectors, Region& table, Region& pending) {
    if (offset < 0x40 || offset > sizeof(config) - 12 || (offset & 3) || config[offset] != 0x11)
        return false;
    const auto* c = config + offset;
    vectors = (little(c + 2, 2) & 0x7ff) + 1;
    const auto t = little(c + 4, 4), p = little(c + 8, 4);
    table = {t & ~7u, unsigned(vectors) * 16, uint8_t(t & 7)};
    pending = {p & ~7u, unsigned((vectors + 63) / 64) * 8, uint8_t(p & 7)};
    const Region regions[]{table, pending};
    for (auto region : regions) {
        if (region.bar >= 6 || !bars[region.bar].memory ||
            region.offset >= bars[region.bar].bytes ||
            region.bytes > bars[region.bar].bytes - region.offset)
            return false;
    }
    return !overlap(table, pending);
}
}
