// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/intel_stolen.hpp>

namespace kernel::device::intel_gop {
bool survey_adln_graphics(RegisterReader reader, GraphicsSnapshot& output) {
    if (!reader.read)
        return false;
    // Register offsets/encoding cross-checked against Linux v6.12's Intel
    // early stolen-memory discovery. Keep the adapter identity-bounded; other
    // generations need review, even if their config fields look similar.
    constexpr unsigned offsets[] = {0, 8, 0x0e, 4, 0x50, 0xc0, 0xc4, 0x10, 0x14, 0x18, 0x1c, 0x60};
    constexpr unsigned widths[] = {4, 4, 1, 2, 2, 4, 4, 4, 4, 4, 4, 4};
    constexpr auto count = sizeof(offsets) / sizeof(*offsets);
    uint64_t values[count]{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < count; ++i) {
            uint64_t value;
            if (!reader.read(reader.context, offsets[i], widths[i], value) ||
                value >= (1ull << (widths[i] * 8)))
                return false;
            if (!pass)
                values[i] = value;
            else if (values[i] != value)
                return false;
            // Refuse before touching device-specific fields on another GPU.
            if ((i == 0 && !adln_gpu_id(value)) || (i == 1 && (value >> 8) != 0x030000) ||
                (i == 2 && (value & 0x7f) != 0))
                return false;
        }
    }
    GraphicsSnapshot s;
    s.msac = values[11];
    s.command = values[3];
    s.control = values[4];
    s.base_low = values[5];
    s.base_high = values[6];
    for (unsigned i = 0; i < 4; ++i)
        s.bars[i] = values[7 + i];
    const unsigned gms = (s.control >> 8) & 0xff;
    // 0xff is reserved; disabled/zero stolen memory is not a display candidate.
    if (!gms || gms == 0xff || s.base_high == UINT32_MAX || s.base_low == UINT32_MAX)
        return false;
    const uint64_t bytes = uint64_t(gms < 0xf0 ? gms * 32 : (gms - 0xf0 + 1) * 4) << 20;
    s.data_begin = (uint64_t(s.base_high) << 32) | (s.base_low & 0xfff00000u);
    if (!s.data_begin || s.data_begin > UINT64_MAX - bytes)
        return false;
    s.data_end = s.data_begin + bytes;
    output = s;
    return true;
}

bool decode_resources(const GraphicsSnapshot& gpu, Resources& result) {
    const unsigned size_mask = (gpu.msac >> 16) & 31;
    const unsigned ggms = (gpu.control >> 6) & 3;
    if (!ggms || gpu.msac == UINT32_MAX || (size_mask & (size_mask + 1)) ||
        (gpu.bars[0] & 15) != 4 || (gpu.bars[2] & 15) != 12)
        return false;
    Resources r;
    r.registers = (uint64_t(gpu.bars[1]) << 32) | (gpu.bars[0] & ~15u);
    r.aperture = (uint64_t(gpu.bars[3]) << 32) | (gpu.bars[2] & ~15u);
    r.aperture_bytes = uint64_t(size_mask + 1) << 27;
    r.table_bytes = (1u << ggms) << 20;
    if (!r.registers || !r.aperture || (r.registers & (r.register_bytes - 1)) ||
        (r.aperture & (r.aperture_bytes - 1)) || r.registers > UINT64_MAX - r.register_bytes ||
        r.aperture > UINT64_MAX - r.aperture_bytes ||
        (r.registers < r.aperture + r.aperture_bytes &&
         r.aperture < r.registers + r.register_bytes))
        return false;
    result = r;
    return true;
}

bool reserved_span(const iommu::ReservedMemory* ranges, size_t count,
                   iommu::ReservedMemory& result) {
    if (!ranges || !count)
        return false;
    uint64_t begin = UINT64_MAX, end = 0, bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto r = ranges[i];
        if (r.begin >= r.end || ((r.begin | r.end) & 4095) ||
            bytes > UINT64_MAX - (r.end - r.begin))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (ranges[j].begin < r.end && r.begin < ranges[j].end)
                return false;
        if (r.begin < begin)
            begin = r.begin;
        if (r.end > end)
            end = r.end;
        bytes += r.end - r.begin;
    }
    if (end - begin != bytes)
        return false;
    result = {begin, end};
    return true;
}

bool survey_adln_graphics_host(RegisterReader reader, GraphicsHostSnapshot& output) {
    if (!reader.read)
        return false;
    // Alder Lake host-bridge GGC/BDSM/BGSM/TSEGMB/TOLUD. Reading these
    // does not size BARs, map memory, unlock registers or alter reservations.
    constexpr unsigned offsets[] = {0, 8, 0x50, 0xb0, 0xb4, 0xb8, 0xbc};
    uint64_t values[7]{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < 7; ++i) {
            uint64_t value;
            const unsigned width = i == 2 ? 2 : 4;
            if (!reader.read(reader.context, offsets[i], width, value) ||
                value >= (1ull << (width * 8)))
                return false;
            if (!pass)
                values[i] = value;
            else if (value != values[i])
                return false;
            if ((i == 0 && !adln_host_id(value)) || (i == 1 && (value >> 8) != 0x060000))
                return false;
        }
    }
    output = {uint32_t(values[2]), uint32_t(values[3]), uint32_t(values[4]), uint32_t(values[5]),
              uint32_t(values[6])};
    return true;
}

bool adln_graphics_reserved_layout(const GraphicsSnapshot& gpu, const GraphicsHostSnapshot& host,
                                   uint64_t begin, uint64_t end) {
    // Preserve only the reviewed, locked, below-4-GiB arrangement. Reconcile
    // both register views with the exact firmware obligation, never expand it.
    constexpr uint32_t address_mask = 0xfff00000u;
    if (((host.data | host.gtt | host.tseg | host.low_top) & ~(address_mask | 1u)) ||
        begin >= end || (begin & ((1u << 20) - 1)) || (end & ((1u << 20) - 1)) ||
        gpu.control != host.control || !(host.control & 1) || gpu.base_high ||
        gpu.base_low != host.data || !(host.data & 1) || !(host.gtt & 1) || !(host.low_top & 1) ||
        !(host.tseg & 1))
        return false;
    const auto data = uint64_t(host.data & address_mask);
    const auto gtt = uint64_t(host.gtt & address_mask);
    const auto top = uint64_t(host.low_top & address_mask);
    const auto tseg = uint64_t(host.tseg & address_mask);
    const unsigned ggms = (host.control >> 6) & 3;
    const unsigned gms = (host.control >> 8) & 0xff;
    if (!ggms || !gms || gms == 0xff || !tseg || tseg >= gtt || gtt >= data || data >= top)
        return false;
    const uint64_t data_bytes = uint64_t(gms < 0xf0 ? gms * 32 : (gms - 0xf0 + 1) * 4) << 20;
    const uint64_t gtt_bytes = (1ull << ggms) << 20;
    return begin == gtt && end == top && data - gtt == gtt_bytes && top - data == data_bytes &&
           gpu.data_begin == data && gpu.data_end == top;
}

bool survey_adln_graphics_translations(RegisterReader reader, unsigned bytes, uint64_t begin,
                                       uint64_t end, uint64_t framebuffer_offset,
                                       uint64_t framebuffer_bytes,
                                       GraphicsTranslationSnapshot& output) {
    if (!reader.read || !bytes || bytes > (8u << 20) || bytes % 8 || begin >= end ||
        (begin & 4095) || (end & 4095) || !framebuffer_bytes ||
        framebuffer_offset > UINT64_MAX - framebuffer_bytes)
        return false;
    const uint64_t first = framebuffer_offset / 4096;
    const uint64_t last = (framebuffer_offset + framebuffer_bytes - 1) / 4096;
    if (last >= bytes / 8)
        return false;
    GraphicsTranslationSnapshot s;
    constexpr uint64_t physical_mask = ((1ull << 46) - 1) & ~4095ull;
    for (unsigned offset = 0; offset < bytes; offset += 8) {
        uint64_t value, again;
        if (!reader.read(reader.context, offset, 8, value) ||
            !reader.read(reader.context, offset, 8, again) || value != again)
            return false;
        const auto index = offset / 8;
        if (!(value & 1)) {
            if (index >= first && index <= last)
                ++s.framebuffer_missing;
            continue;
        }
        ++s.present;
        // The integrated backend uses system memory. Local-memory or unknown bits
        // cannot be treated as an ordinary physical page inside the reservation.
        if (value & ~(physical_mask | 1))
            ++s.unsupported;
        const auto physical = value & physical_mask;
        if (physical < begin || physical >= end) {
            if (!s.outside) {
                s.first_outside_index = index;
                s.first_outside_entry = value;
            }
            ++s.outside;
        }
    }
    output = s;
    return true;
}
}
