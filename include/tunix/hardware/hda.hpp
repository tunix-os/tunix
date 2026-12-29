// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * High Definition Audio controller contract. The driver chooses routes, stream
 * format and timing. The provider owns all MMIO writes and builds fixed cyclic
 * descriptor lists outside the driver's CPU mappings. LPIB is read directly.
 * See Intel High Definition Audio 1.0a §§3.3, 3.6 and 6.3.
 */
#pragma once

#include <stdint.h>

namespace tunix::hda {
// Dedicated input and output descriptors each have a four-bit count in GCAP.
// Bidirectional descriptors need a separate direction protocol.
constexpr unsigned max_streams = 2 * 15;

constexpr unsigned inputs(uint16_t caps) {
    return (caps >> 8) & 15;
}

constexpr unsigned outputs(uint16_t caps) {
    return caps >> 12;
}

constexpr unsigned streams(uint16_t caps) {
    return inputs(caps) + outputs(caps);
}

constexpr unsigned tag(uint16_t caps, unsigned index) {
    return 1 + (index < inputs(caps) ? index : index - inputs(caps));
}

constexpr unsigned base(unsigned index) {
    return 0x80 + 32 * index;
}

constexpr unsigned position(unsigned index) {
    return base(index) + 4;
}

/// Eight IOC descriptors make one 128-byte aligned list per stream and a
/// ~40 ms runway at a 5 ms period. This is a DMA reuse horizon, not the
/// initial playback latency. The driver can start with a shorter lead.
constexpr unsigned periods = 8, alignment = 128;
constexpr unsigned descriptors = periods * 16;
static_assert(max_streams * descriptors <= 4096);

struct Format {
    uint16_t wire;
    unsigned rate;
};

// Standard HDA PCM base rate, multiplier, divisor and width fields. Prefer
// the common 48 kHz family. The pin's converter must advertise each format.
inline constexpr Format formats[]{{0x10, 48000},   {0x4010, 44100},  {0x810, 96000},
                                  {0x4810, 88200}, {0x1810, 192000}, {0x5810, 176400},
                                  {0xa10, 32000},  {0x110, 24000},   {0x4110, 22050},
                                  {0x210, 16000},  {0x4310, 11025},  {0x510, 8000}};

constexpr unsigned rate(uint16_t wire) {
    for (const auto& f : formats)
        if ((wire & ~1u) == f.wire)
            return f.rate;
    return 0;
}

constexpr unsigned stride(uint16_t wire) {
    return 2 * (1 + (wire & 1));
}

constexpr unsigned period_bytes(uint16_t wire) {
    const auto bytes = (rate(wire) * stride(wire) + 199) / 200;
    return (bytes + alignment - 1) & ~(alignment - 1);
}

constexpr unsigned area = [] {
    unsigned largest = 0;
    for (const auto& f : formats) {
        unsigned bytes = period_bytes(f.wire | 1) * periods;
        if (bytes > largest)
            largest = bytes;
    }
    return (largest + 4095) & ~4095u;
}();

/// Arguments for TUNIX_DEVICE_AUDIO_CONTROL. Reserved bits must be zero.
/// A codec verb is a standard 32-bit immediate command. The result occupies
/// sequence. Start/stop select a descriptor by its GCAP index.
enum class Control : uint32_t { verb = 1, begin, stop };

constexpr uint64_t command(Control op, uint32_t argument) {
    return (uint64_t(op) << 32) | argument;
}

constexpr uint64_t start(unsigned index, uint16_t wire) {
    return command(Control::begin, (index << 16) | wire);
}

constexpr uint64_t stop(unsigned index) {
    return command(Control::stop, index << 16);
}
} // namespace tunix::hda
