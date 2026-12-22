// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <tunix/intel_display.h>
#include <stdint.h>

namespace kernel::device::intel_display {

inline constexpr unsigned watermark_levels = 6; // Display 13 with separate SAGV levels.

struct DisplayLatency {
    uint16_t level[watermark_levels]{};
    uint32_t sagv{};
};

struct PlaneWatermarks {
    uint32_t level[watermark_levels]{};
    uint32_t trans{}, sagv{}, sagv_trans{}, line_time{};
};

constexpr uint64_t ceil_div(uint64_t n, uint64_t d) {
    return n / d + (n % d != 0);
}

/** Compute the display 13 linear single-plane watermarks using i915 v6.12
 * skl_watermark.c's method selection and 512-byte DDB block geometry.
 * The caller owns DDB allocation and supplies the firmware mailbox latencies.
 */
constexpr bool plan_watermarks(const tunix_intel_mode& t, DisplayLatency latency,
                               unsigned ddb_blocks, bool ipc, PlaneWatermarks& out) {
    if (!t.width || !t.htotal || !t.clock_khz || t.vtotal <= t.height || !latency.level[0])
        return false;
    const auto line_us = ceil_div(uint64_t(t.htotal) * 1000, t.clock_khz);
    const auto line_blocks = ceil_div(uint64_t(t.width) * 4, 512) + 1;
    out = {};
    const auto units = ceil_div(uint64_t(t.htotal) * 8000, t.clock_khz);
    out.line_time = units > 511 ? 511 : units;

    auto level = [&](uint64_t us, unsigned& blocks, unsigned& lines) {
        const uint64_t demand = us * t.clock_khz;
        const auto wait_lines = ceil_div(demand, uint64_t(t.htotal) * 1000);
        // Method 1 measures bytes consumed during the latency interval.
        // Keep the exact rational until final rounding for blocks and lines.
        constexpr unsigned denominator = 512000;
        const uint64_t scaled = us >= line_us || (t.htotal < 128 && t.width < 128)
                                    ? wait_lines * line_blocks * denominator
                                    : demand * 4 + denominator;
        const auto fetch_blocks = ceil_div(scaled, denominator) + 1;
        const auto rounded = fetch_blocks < line_blocks ? line_blocks : fetch_blocks;
        const auto fetch_lines = ceil_div(scaled, denominator * line_blocks);
        if (rounded > 4095 || fetch_lines > 255 || rounded + ceil_div(rounded, 10) + 1 > ddb_blocks)
            return false;
        blocks = rounded;
        lines = fetch_lines;
        return true;
    };

    unsigned level0_lines = 0;
    for (unsigned i = 0; i < watermark_levels && latency.level[i]; ++i) {
        unsigned blocks, lines;
        const auto blank = uint64_t(t.vtotal - t.height);
        const auto worst_start_delay = 4; // Transcoder frame-start delay field is 2 bits + 1.
        const auto sleep =
            i ? ceil_div(uint64_t(latency.level[i]) * t.clock_khz, uint64_t(t.htotal) * 1000) : 0;
        if (!level(latency.level[i], blocks, lines) ||
            worst_start_delay + sleep + (i ? level0_lines : lines) > blank)
            break;
        out.level[i] = 1u << 31 | lines << 14 | blocks;
        if (!i)
            level0_lines = lines;
    }
    if (!out.level[0])
        return false;

    unsigned blocks, lines;
    if (!level(uint64_t(latency.level[0]) + latency.sagv, blocks, lines))
        return false; // Keep memory-frequency policy unchanged.
    out.sagv = 1u << 31 | lines << 14 | blocks;
    if (ipc) {
        // i915's display >=11 linear transition watermark adds 14 blocks.
        constexpr unsigned margin = 14;
        const auto base = out.level[0] & 4095;
        if (base + margin + 1 > ddb_blocks || blocks + margin + 1 > ddb_blocks ||
            base + margin > 4095 || blocks + margin > 4095)
            return false;
        out.trans = 1u << 31 | (base + margin);
        out.sagv_trans = 1u << 31 | (blocks + margin);
    }
    return true;
}

}
