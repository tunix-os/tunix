// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "hid_limits.hpp"
#include <stdint.h>

namespace tunix::hid {
struct ReportGeometry {
    uint16_t input = 0, output = 0, feature = 0;
};

/** Size transport buffers from the largest report of each type. The class
 * driver interprets usage pages and individual fields independently. */
inline bool report_geometry(const uint8_t* descriptor, size_t bytes, ReportGeometry& result) {
    if (!descriptor || !bytes || bytes > descriptor_bytes)
        return false;

    struct Global {
        unsigned size = 0, count = 0, id = 0;
    } global, stack[global_stack];
    unsigned depth = 0;
    uint32_t totals[3][256]{}; // Report IDs are one byte on the wire.
    for (size_t at = 0; at < bytes;) {
        const uint8_t prefix = descriptor[at++];
        if (prefix == 0xfe) { // Skip a framed opaque long item.
            if (bytes - at < 2 || descriptor[at] > bytes - at - 2)
                return false;
            at += size_t(descriptor[at]) + 2;
            continue;
        }
        const unsigned size = (prefix & 3) == 3 ? 4 : prefix & 3;
        if (size > bytes - at)
            return false;
        uint32_t value = 0;
        for (unsigned n = 0; n < size; ++n)
            value |= uint32_t(descriptor[at++]) << (8 * n);
        const unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (type == 1) {
            switch (tag) {
            case 7:
                if (value > item_bits)
                    return false;
                global.size = value;
                break;
            case 8:
                if (!value || value >= 256)
                    return false;
                global.id = value;
                break;
            case 9:
                if (value > item_count)
                    return false;
                global.count = value;
                break;
            case 10:
                if (size || depth == global_stack)
                    return false;
                stack[depth++] = global;
                break;
            case 11:
                if (size || !depth)
                    return false;
                global = stack[--depth];
                break;
            default:
                break;
            }
        } else if (!type && (tag == 8 || tag == 9 || tag == 11)) {
            auto& bits = totals[tag == 11 ? 2 : tag - 8][global.id];
            const auto added = global.size * global.count;
            if (added > report_bits - bits)
                return false;
            bits += added;
        }
    }
    if (depth)
        return false;

    auto maximum = [](const uint32_t (&reports)[256]) {
        unsigned size = 0;
        for (unsigned i = 0; i < 256; ++i) {
            if (!reports[i])
                continue;
            const auto next = (reports[i] + 7) / 8 + (i != 0);
            if (next > size)
                size = next;
        }
        return uint16_t(size);
    };
    result = {maximum(totals[0]), maximum(totals[1]), maximum(totals[2])};
    return true;
}
}
