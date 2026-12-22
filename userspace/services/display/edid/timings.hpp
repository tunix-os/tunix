// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace tunix::display::edid {

inline constexpr size_t block_size = 128;

enum Flags : uint32_t { positive_hsync = 1, positive_vsync = 2, interlaced = 4, double_clock = 8 };

/** Full timing identity, including blanking and sync polarities. Width and
 * height alone cannot distinguish, for example, 60 Hz and 120 Hz. */
struct Timing {
    uint32_t clock_khz{};
    uint32_t width{}, hsync_start{}, hsync_end{}, htotal{};
    uint32_t height{}, vsync_start{}, vsync_end{}, vtotal{};
    uint32_t flags{};

    bool operator==(const Timing&) const = default;

    uint32_t refresh_mhz() const {
        const auto total = uint64_t(htotal) * vtotal;
        return total ? (uint64_t(clock_khz) * 1000000 * (flags & interlaced ? 2 : 1) + total / 2) /
                           total
                     : 0;
    }
};

struct Sink {
    uint16_t width_mm{}, height_mm{};
    unsigned extensions{};
};

inline bool checksum(const uint8_t* data, size_t bytes) {
    uint8_t sum = 0;
    for (size_t i = 0; i < bytes; ++i)
        sum += data[i];
    return !sum;
}

inline bool inspect(const uint8_t* base, Sink& sink) {
    constexpr uint8_t signature[]{0, 255, 255, 255, 255, 255, 255, 0};
    if (__builtin_memcmp(base, signature, sizeof(signature)) || !checksum(base, block_size) ||
        base[18] != 1 || base[19] > 4)
        return false;
    sink = {uint16_t(base[21] * 10), uint16_t(base[22] * 10), base[126]};
    // EDID 1.4 can encode aspect ratio in this pair if one dimension is zero.
    if (!sink.width_mm || !sink.height_mm)
        sink.width_mm = sink.height_mm = 0;
    return true;
}

namespace detail {
#include "timing_tables.hpp"

inline uint32_t le16(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
}

template <class Visitor> bool emit(const Timing& t, bool preferred, Visitor& visit) {
    if (!t.clock_khz || !t.width || !t.height || t.width > t.hsync_start ||
        t.hsync_start >= t.hsync_end || t.hsync_end > t.htotal || t.height > t.vsync_start ||
        t.vsync_start >= t.vsync_end || t.vsync_end > t.vtotal)
        return true;
    return visit(t, preferred);
}

template <class Visitor> bool detailed(const uint8_t* d, bool preferred, Visitor& visit) {
    // Only digital separate sync can be represented by this timing model.
    const auto clock = le16(d) * 10;
    if (!clock || (d[17] & 0x18) != 0x18 || (d[17] & 0x60))
        return true;
    const auto w = d[2] | uint32_t(d[4] & 0xf0) << 4;
    const auto h = d[5] | uint32_t(d[7] & 0xf0) << 4;
    const auto hs = w + d[8] + (uint32_t(d[11] & 0xc0) << 2);
    const auto vs = h + (d[10] >> 4) + (uint32_t(d[11] & 0x0c) << 2);
    return emit({clock, w, hs, hs + d[9] + (uint32_t(d[11] & 0x30) << 4),
                 w + d[3] + (uint32_t(d[4] & 15) << 8), h, vs,
                 vs + (d[10] & 15u) + (uint32_t(d[11] & 3) << 4),
                 h + d[6] + (uint32_t(d[7] & 15) << 8),
                 uint32_t((d[17] >> 1) & 3) | (d[17] & 0x80 ? interlaced : 0u)},
                preferred, visit);
}

template <class Visitor>
bool standard(const uint8_t* pair, bool modern_aspect, bool supports_rb, Visitor& visit) {
    if ((!pair[0] && !pair[1]) || (pair[0] == 1 && pair[1] == 1) ||
        (pair[0] == 0x20 && pair[1] == 0x20))
        return true;
    const uint32_t w = (pair[0] + 31) * 8;
    const uint32_t heights[]{modern_aspect ? w * 10 / 16 : w, w * 3 / 4, w * 4 / 5, w * 9 / 16};
    const auto h = heights[pair[1] >> 6];
    const uint32_t refresh = (pair[1] & 63) + 60;
    // Exact DMT dimensions and rounded refresh. A non-DMT standard timing
    // requires the sink's GTF/CVT formula, handled separately from DMT.
    const Timing* conventional = nullptr;
    for (const auto& t : dmt) {
        if (t.width != w || t.height != h || (t.flags & interlaced) ||
            (t.refresh_mhz() + 500) / 1000 != refresh)
            continue;
        const bool rb = t.htotal - t.width == 160 && t.hsync_end - t.width == 80 &&
                        t.hsync_end - t.hsync_start == 32 && t.vsync_start - t.height == 3;
        if (rb && supports_rb)
            return visit(t, false);
        if (!rb && !conventional)
            conventional = &t;
    }
    return !conventional || visit(*conventional, false);
}

/** CTA includes both integer and 1000/1001 rates for several VICs.
 * Its 240- and 480-line entries use the fractional reference clock. */
template <class Visitor> bool cta_timing(Timing timing, bool preferred, Visitor& visit) {
    if (!visit(timing, preferred))
        return false;
    const auto nominal_refresh = (timing.refresh_mhz() + 500) / 1000;
    if (!nominal_refresh || nominal_refresh % 6)
        return true;
    if (timing.height == 240 || timing.height == 480)
        timing.clock_khz = (uint64_t(timing.clock_khz) * 1001 + 500) / 1000;
    else
        timing.clock_khz = (uint64_t(timing.clock_khz) * 1000 + 500) / 1001;
    return visit(timing, false);
}

template <class Visitor> bool cta_extension(const uint8_t* data, Visitor& visit) {
    const size_t offset = data[2];
    if (!offset || offset < 4 || offset > 127)
        return true;
    // Validate the complete data block collection before emitting a mode.
    for (size_t i = 4; i < offset;) {
        const size_t length = data[i++] & 31;
        if (length > offset - i)
            return true;
        i += length;
    }
    for (size_t i = 4; i < offset;) {
        const auto header = data[i++];
        const size_t length = header & 31;
        if ((header >> 5) == 2) {
            for (size_t j = 0; j < length; ++j) {
                const auto svd = data[i + j];
                const bool native = svd >= 129 && svd <= 192;
                const unsigned vic = native ? svd & 127 : svd;
                if (vic && vic <= sizeof(cta) / sizeof(*cta)) {
                    if (!cta_timing(cta[vic - 1], native, visit))
                        return false;
                } else if (vic >= 193 && vic - 193 < sizeof(cta_extended) / sizeof(*cta_extended)) {
                    if (!cta_timing(cta_extended[vic - 193], false, visit))
                        return false;
                }
            }
        }
        i += length;
    }
    for (size_t i = offset; i + 18 <= 127; i += 18) {
        const auto native = (i - offset) / 18 < (data[3] & 15u);
        if (!detailed(data + i, native, visit))
            return false;
    }
    return true;
}

template <class Visitor> bool displayid_extension(const uint8_t* data, Visitor& visit) {
    const bool type2 = data[1] == 0x20;
    const size_t end = 5 + data[2];
    if ((data[1] != 0x12 && data[1] != 0x13 && !type2) || end >= 127 || !checksum(data + 1, end))
        return true;
    for (size_t i = 5; i + 3 <= end;) {
        const bool timings = data[i] == (type2 ? 0x22 : 3);
        const size_t length = data[i + 2];
        i += 3;
        if (length > end - i)
            return true;
        if (timings && length % 20 == 0) {
            for (size_t j = 0; j < length; j += 20) {
                const auto* d = data + i + j;
                const auto w = le16(d + 4) + 1, h = le16(d + 12) + 1;
                const auto hs = w + (le16(d + 8) & 0x7fff) + 1;
                const auto vs = h + (le16(d + 16) & 0x7fff) + 1;
                const auto clock = (le16(d) + (uint32_t(d[2]) << 16) + 1) * (type2 ? 1 : 10);
                if (!emit({clock, w, hs, hs + le16(d + 10) + 1, w + le16(d + 6) + 1, h, vs,
                           vs + le16(d + 18) + 1, h + le16(d + 14) + 1,
                           (d[9] & 0x80 ? positive_hsync : 0u) |
                               (d[17] & 0x80 ? positive_vsync : 0u) |
                               (d[3] & 0x10 ? interlaced : 0u)},
                          d[3] & 0x80, visit))
                    return false;
            }
        }
        i += length;
    }
    return true;
}
}

/** Walk one checksummed EDID block. The callback controls allocation,
 * duplicate elimination and backend admission. Extensions must belong to
 * the same connector snapshot as a separately validated base block. */
template <class Visitor> bool timings(const uint8_t* data, unsigned block, Visitor&& visit) {
    using namespace detail;
    if (block) {
        if (!checksum(data, block_size))
            return false;
        if (data[0] == 2)
            return cta_extension(data, visit);
        if (data[0] == 0x70)
            return displayid_extension(data, visit);
        return true;
    }
    Sink sink;
    if (!inspect(data, sink))
        return false;
    // i915 uses the CVT Reduced Blanking bit in v1.4's range
    // descriptor and the digital-input indication on older EDIDs.
    bool supports_rb = data[19] < 4 && (data[20] & 0x80);
    for (size_t i = 54; i < 126 && !supports_rb; i += 18)
        supports_rb = !data[i] && !data[i + 1] && !data[i + 2] && data[i + 3] == 0xfd &&
                      data[i + 10] == 4 && (data[i + 15] & 0x10);
    for (size_t i = 54; i < 126; i += 18) {
        if (!detailed(data + i, i == 54 && (data[19] >= 4 || (data[24] & 2)), visit))
            return false;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 0xfa)
            for (size_t p = 5; p < 17; p += 2)
                if (!standard(data + i + p, data[19] >= 3, supports_rb, visit))
                    return false;
    }
    for (size_t i = 38; i < 54; i += 2)
        if (!standard(data + i, data[19] >= 3, supports_rb, visit))
            return false;
    const auto established_bits =
        data[35] | (uint32_t(data[36]) << 8) | (uint32_t(data[37] & 128) << 9);
    for (size_t i = 0; i < sizeof(established) / sizeof(*established); ++i)
        if ((established_bits & (1u << i)) && !visit(established[i], false))
            return false;
    return true;
}

}
