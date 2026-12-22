// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_allocation_io.hpp>

namespace kernel::pci {
bool program_allocation(ConfigWriter io, const AllocationNode* nodes, const AllocationIdentity* ids,
                        const AllocationPlan& plan, AllocationState& state) {
    if (state != AllocationState::untouched || !nodes || !ids || !plan.count ||
        plan.count > plan.nodes.size || !io.config.read || !io.write)
        return false;
    // The plan is a kernel-owned planner result, but check every index and
    // encoding before the first access. Bad callers must not cause truncation
    // or indexing outside the six BAR registers.
    for (size_t i = 0; i < plan.count; ++i) {
        const auto& n = nodes[i];
        const auto& p = plan.nodes[i];
        if (n.count > 6 || (n.bridge && n.count) || p.address.device > 31 ||
            p.address.function > 7 || p.address.device != n.device ||
            p.address.function != n.function ||
            (n.parent != SIZE_MAX && (n.parent >= i || !nodes[n.parent].bridge ||
                                      p.address.bus != plan.nodes[n.parent].secondary ||
                                      p.address.segment != plan.nodes[n.parent].address.segment)))
            return false;
        unsigned occupied = 0;
        for (size_t b = 0; b < n.count; ++b) {
            const auto& bar = n.bars[b];
            if (bar.index >= 6 || unsigned(bar.space) > 2 || !bar.bytes ||
                (bar.bytes & (bar.bytes - 1)) ||
                bar.bytes < (bar.space == AllocationSpace::io ? 4u : 16u) ||
                (bar.wide && (bar.index == 5 || bar.space == AllocationSpace::io)))
                return false;
            const auto range = p.bars[bar.index];
            const unsigned mask = (bar.wide ? 3u : 1u) << bar.index;
            if ((occupied & mask) || !range.begin || range.end <= range.begin ||
                range.end - range.begin != bar.bytes || (range.begin & (bar.bytes - 1)) ||
                (!bar.wide && range.end > 0x100000000ull) ||
                (bar.space == AllocationSpace::io && range.end > 0x10000) ||
                (n.parent != SIZE_MAX &&
                 !plan.nodes[n.parent].windows[unsigned(bar.space)].contains(range)))
                return false;
            occupied |= mask;
        }
        for (unsigned space = 0; space < 3; ++space) {
            const auto range = p.windows[space];
            if (!range.begin && !range.end)
                continue;
            const uint64_t mask = space ? 0xfffff : 0xfff;
            if (!n.bridge || range.end <= range.begin || (range.begin & mask) ||
                (range.end & mask) || (space == 0 && range.end > 0x10000) ||
                (space == 1 && range.end > 0x100000000ull) ||
                (n.parent != SIZE_MAX && !plan.nodes[n.parent].windows[space].contains(range)))
                return false;
        }
    }
    const auto read = [&](Address a, uint16_t offset, unsigned width, uint32_t& value) {
        return io.config.read(io.config.context, a, offset, width, value);
    };
    const auto write = [&](Address a, uint16_t offset, unsigned width, uint32_t value) {
        state = AllocationState::published;
        uint32_t observed;
        return io.write(io.config.context, a, offset, width, value) &&
               read(a, offset, width, observed) && observed == value;
    };
    for (size_t i = 0; i < plan.count; ++i) {
        const auto& n = nodes[i];
        const auto& p = plan.nodes[i];
        uint32_t identity, command, header;
        if (!read(p.address, 0, 4, identity) || identity != ids[i].identity ||
            !read(p.address, 4, 2, command) || (command & 7) || !read(p.address, 0x0e, 1, header) ||
            (header & 0x7f) != ids[i].header || ids[i].header != (n.bridge ? 1 : 0))
            return false;
        if (n.bridge) {
            uint32_t buses, bar0, bar1;
            // This allocator does not place the bridge's own BARs. They must
            // remain reset/unassigned; the provider keeps their consumers idle.
            if (!read(p.address, 0x10, 4, bar0) || bar0 || !read(p.address, 0x14, 4, bar1) ||
                bar1 || !read(p.address, 0x18, 4, buses) || (buses & 0xffffff) || !p.secondary ||
                p.secondary > p.subordinate ||
                !write(p.address, 0x18, 4,
                       (buses & 0xff000000) | p.address.bus | uint32_t(p.secondary) << 8 |
                           uint32_t(p.subordinate) << 16))
                return false;
        } else {
            unsigned occupied = 0;
            for (size_t b = 0; b < n.count; ++b) {
                const auto& bar = n.bars[b];
                const auto range = p.bars[bar.index];
                const bool port = bar.space == AllocationSpace::io;
                uint32_t saved, upper = 0;
                const uint32_t flags =
                    port ? 1
                         : (bar.wide ? 4 : 0) | (bar.space == AllocationSpace::prefetch ? 8 : 0);
                if (!read(p.address, 0x10 + 4 * bar.index, 4, saved) || saved != flags ||
                    (bar.wide && (!read(p.address, 0x14 + 4 * bar.index, 4, upper) || upper)) ||
                    range.end <= range.begin || range.end - range.begin != bar.bytes ||
                    (range.begin & (bar.bytes - 1)) ||
                    !write(p.address, 0x10 + 4 * bar.index, 4, uint32_t(range.begin) | flags) ||
                    (bar.wide && !write(p.address, 0x14 + 4 * bar.index, 4, range.begin >> 32)))
                    return false;
                occupied |= (bar.wide ? 3 : 1) << bar.index;
            }
            // Provider descriptions must account for every implemented BAR.
            // Zero-valued BARs do not prove absence: completeness comes from the
            // provider contract, never from destructive sizing of unknown hardware.
            for (unsigned b = 0; b < 6; ++b) {
                uint32_t value;
                if (!(occupied & (1u << b)) && (!read(p.address, 0x10 + b * 4, 4, value) || value))
                    return false;
            }
        }
    }
    // Program forwarding while all decoders remain disabled, bottom-up. IO
    // upper words are zero for the initial 16-bit IO allocation policy.
    for (size_t i = plan.count; i--;) {
        const auto& n = nodes[i];
        const auto& p = plan.nodes[i];
        uint32_t decoding = 0;
        if (n.bridge) {
            const auto io_window = p.windows[0], mem = p.windows[1], pref = p.windows[2];
            uint32_t io_type, pref_type;
            if (!read(p.address, 0x1c, 2, io_type) || !read(p.address, 0x24, 4, pref_type))
                return false;
            io_type &= 0x0101;
            pref_type &= 0x00010001;
            const uint32_t io_value =
                io_window.end ? ((io_window.begin >> 8) & 0xf0) | ((io_window.end - 1) & 0xf000)
                              : 0xf0;
            const uint32_t mem_value =
                mem.end ? ((mem.begin >> 16) & 0xfff0) | ((mem.end - 1) & 0xfff00000) : 0xfff0;
            const uint32_t pref_value =
                pref.end ? ((pref.begin >> 16) & 0xfff0) | ((pref.end - 1) & 0xfff00000) : 0xfff0;
            if ((pref.end > 0x100000000ull && pref_type != 0x00010001) ||
                !write(p.address, 0x1c, 2, io_value | io_type) ||
                (io_type && !write(p.address, 0x30, 4, 0)) ||
                !write(p.address, 0x20, 4, mem_value) ||
                !write(p.address, 0x24, 4, pref_value | pref_type) ||
                (pref_type && (!write(p.address, 0x28, 4, pref.end ? pref.begin >> 32 : 0) ||
                               !write(p.address, 0x2c, 4, pref.end ? (pref.end - 1) >> 32 : 0))))
                return false;
            decoding = (io_window.end ? 1 : 0) | (mem.end || pref.end ? 2 : 0);
        } else {
            for (size_t b = 0; b < n.count; ++b)
                decoding |= n.bars[b].space == AllocationSpace::io ? 1 : 2;
        }
        uint32_t command;
        if (!read(p.address, 4, 2, command) || (command & 7) ||
            !write(p.address, 4, 2, command | decoding))
            return false;
    }
    state = AllocationState::configured;
    return true;
}
}
