// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_allocation.hpp>

namespace kernel::pci {
namespace {
constexpr size_t spaces = 3;

bool align(uint64_t value, uint64_t alignment, uint64_t& out) {
    if (!alignment || (alignment & (alignment - 1)) || value > UINT64_MAX - (alignment - 1))
        return false;
    out = (value + alignment - 1) & ~(alignment - 1);
    return true;
}

bool append(uint64_t& cursor, uint64_t bytes, uint64_t alignment, uint64_t& offset) {
    if (!align(cursor, alignment, offset) || offset > UINT64_MAX - bytes)
        return false;
    cursor = offset + bytes;
    return true;
}

struct Layout {
    uint64_t bytes[spaces]{}, alignment[spaces]{1, 1, 1};
    uint64_t limit[spaces]{0x10000, 0x100000000ull, UINT64_MAX};
    uint64_t base[spaces]{};
    uint64_t bar_offset[6]{}, child_offset[spaces]{};
};
}

bool plan_allocation(uint16_t segment, uint8_t root_bus, uint8_t first_bus, uint8_t last_bus,
                     const AllocationNode* nodes, size_t count, const AllocationAperture* apertures,
                     size_t aperture_count, const AllocationAperture* exclusions, size_t excluded,
                     AllocationPlan& output) {
    output.count = 0;
    if (!nodes || !count || count == SIZE_MAX || !apertures || !aperture_count ||
        aperture_count > SIZE_MAX - excluded || (excluded && !exclusions) ||
        excluded >= SIZE_MAX - spaces || first_bus <= root_bus || last_bus < first_bus)
        return false;
    for (size_t i = 0; i < aperture_count + excluded; ++i) {
        const auto& a = i < aperture_count ? apertures[i] : exclusions[i - aperture_count];
        if (unsigned(a.space) >= spaces || a.range.begin >= a.range.end)
            return false;
    }
    OwnedArray<Layout> layout; // The final entry represents the supplied root apertures.
    if (!layout.allocate(count + 1) || !output.nodes.ensure(count))
        return false;

    // Each allocated bus has its own 8-bit device/function address space.
    // Fund a bitmap when the first function on that bus is encountered.
    struct OccupiedFunctions {
        uint64_t words[4]{};
    };

    OwnedArray<OccupiedFunctions> functions;
    uint16_t next_bus = first_bus;
    for (size_t i = 0; i < count; ++i) {
        const auto& n = nodes[i];
        auto& p = output.nodes[i];
        p = {};
        if ((n.parent != SIZE_MAX && (n.parent >= i || !nodes[n.parent].bridge)) || n.device > 31 ||
            n.function > 7 || n.count > 6 || (n.bridge && n.count))
            return false;
        p.address = {segment, n.parent == SIZE_MAX ? root_bus : output.nodes[n.parent].secondary,
                     n.device, n.function};
        const unsigned bus_index = n.parent == SIZE_MAX ? 0 : 1 + p.address.bus - first_bus;
        if (!functions.ensure(bus_index + 1))
            return false;
        const unsigned devfn = n.device * 8 + n.function;
        auto& word = functions[bus_index].words[devfn / 64];
        const uint64_t bit = uint64_t(1) << (devfn % 64);
        if (word & bit)
            return false;
        word |= bit;
        if (n.bridge) {
            if (next_bus > last_bus)
                return false;
            p.secondary = p.subordinate = next_bus++;
            for (auto parent = n.parent; parent != SIZE_MAX; parent = nodes[parent].parent)
                output.nodes[parent].subordinate = p.secondary;
        }
        // A closed subtree cannot be reopened after a sibling: its bus interval
        // must remain contiguous and disjoint from other forwarding bridges.
        if (n.parent != SIZE_MAX) {
            auto previous = i - 1;
            while (previous != SIZE_MAX && previous != n.parent)
                previous = nodes[previous].parent;
            if (previous != n.parent)
                return false;
        }
        unsigned occupied = 0;
        for (size_t b = 0; b < n.count; ++b) {
            const auto& bar = n.bars[b];
            const auto s = unsigned(bar.space);
            if (!bar.bytes || (bar.bytes & (bar.bytes - 1)) || bar.index >= 6 || s >= spaces ||
                (bar.wide && (bar.index == 5 || bar.space == AllocationSpace::io)) ||
                bar.bytes < (s == 0 ? 4u : 16u))
                return false;
            const unsigned mask = (bar.wide ? 3u : 1u) << bar.index;
            if (occupied & mask)
                return false;
            occupied |= mask;
            auto& l = layout[i];
            if (!append(l.bytes[s], bar.bytes, bar.bytes, l.bar_offset[b]))
                return false;
            if (bar.bytes > l.alignment[s])
                l.alignment[s] = bar.bytes;
            if (!bar.wide && l.limit[s] > 0x100000000ull)
                l.limit[s] = 0x100000000ull;
        }
    }
    // Aggregate leaf demand into bridges, rounding forwarding windows to their
    // register granularity. Parent alignment preserves every descendant BAR.
    for (size_t i = count; i--;) {
        const auto& n = nodes[i];
        auto& l = layout[i];
        auto& parent = layout[n.parent == SIZE_MAX ? count : n.parent];
        for (size_t s = 0; s < spaces; ++s) {
            if (!l.bytes[s])
                continue;
            if (n.bridge) {
                const uint64_t granularity = s ? 0x100000 : 0x1000;
                if (l.alignment[s] < granularity)
                    l.alignment[s] = granularity;
                if (!align(l.bytes[s], granularity, l.bytes[s]))
                    return false;
            }
            if (!append(parent.bytes[s], l.bytes[s], l.alignment[s], l.child_offset[s]))
                return false;
            if (parent.alignment[s] < l.alignment[s])
                parent.alignment[s] = l.alignment[s];
            if (parent.limit[s] > l.limit[s])
                parent.limit[s] = l.limit[s];
        }
    }

    device::Range chosen[spaces]{};
    for (size_t s = 0; s < spaces; ++s) {
        const auto& l = layout[count];
        if (!l.bytes[s])
            continue;
        bool found = false;
        for (size_t a = 0; a < aperture_count && !found; ++a) {
            const auto& aperture = apertures[a];
            if (unsigned(aperture.space) != s)
                continue;
            uint64_t candidate;
            if (!align(aperture.range.begin ? aperture.range.begin : l.alignment[s], l.alignment[s],
                       candidate))
                continue;
            // Each retry passes at least one exclusion; no numeric address scan.
            for (size_t attempt = 0; attempt <= excluded + spaces; ++attempt) {
                if (candidate > UINT64_MAX - l.bytes[s])
                    break;
                const device::Range proposed{candidate, candidate + l.bytes[s]};
                if (proposed.end > aperture.range.end || proposed.end > l.limit[s])
                    break;
                uint64_t next = candidate;
                for (size_t e = 0; e < excluded + s; ++e) {
                    const auto range = e < excluded ? exclusions[e].range : chosen[e - excluded];
                    const auto kind = e < excluded ? unsigned(exclusions[e].space) : e - excluded;
                    // Prefetch and nonprefetch share the physical memory space.
                    if ((kind == 0) == (s == 0) && proposed.overlaps(range) && range.end > next)
                        next = range.end;
                }
                if (next == candidate) {
                    chosen[s] = proposed;
                    layout[count].base[s] = candidate;
                    found = true;
                    break;
                }
                if (!align(next, l.alignment[s], candidate))
                    break;
            }
        }
        if (!found)
            return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& n = nodes[i];
        const auto parent = n.parent == SIZE_MAX ? count : n.parent;
        for (size_t s = 0; s < spaces; ++s) {
            if (!layout[i].bytes[s])
                continue;
            layout[i].base[s] = layout[parent].base[s] + layout[i].child_offset[s];
            if (n.bridge)
                output.nodes[i].windows[s] = {layout[i].base[s],
                                              layout[i].base[s] + layout[i].bytes[s]};
        }
        for (size_t b = 0; b < n.count; ++b) {
            const auto& bar = n.bars[b];
            const auto start = layout[i].base[unsigned(bar.space)] + layout[i].bar_offset[b];
            output.nodes[i].bars[bar.index] = {start, start + bar.bytes};
        }
    }
    output.count = count;
    return true;
}
}
