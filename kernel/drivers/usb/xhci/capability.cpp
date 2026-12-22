// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_capability.hpp>
#include "../../handoff/internal.hpp"

namespace kernel::usb::xhci {
namespace {
bool within(uint32_t base, uint32_t size, uint32_t bytes) {
    return base <= bytes && size <= bytes - base;
}

bool overlap(uint32_t a, uint32_t n, uint32_t b, uint32_t m) {
    return uint64_t(a) < uint64_t(b) + m && uint64_t(b) < uint64_t(a) + n;
}
}

bool inspect(device::ControllerReader io, Capability& output) {
    output = {};
    Capability c;
    uint32_t header, structural, structural2, capability, doors, runtime;
    using device::handoff::read;
    if (!read(io, 0, header) || !read(io, 4, structural) || !read(io, 8, structural2) ||
        !read(io, 0x10, capability) || !read(io, 0x14, doors) || !read(io, 0x18, runtime))
        return false;
    c.operation = header & 255;
    c.version = header >> 16;
    c.slots = structural & 255;
    c.interrupters = (structural >> 8) & 2047;
    c.ports = structural >> 24;
    c.scratchpads = ((structural2 >> 27) & 31) | ((structural2 >> 16) & 0x3e0);
    c.event_segments = 1u << ((structural2 >> 4) & 15);
    c.address64 = capability & 1;
    c.context64 = capability & 4;
    c.extended = (capability >> 16) * 4;
    c.doorbells = doors & ~3u;
    c.runtime = runtime & ~31u;
    // Require the xHCI 1.0 baseline and validate each register span before
    // forming MMIO pointers. Later revisions can implement the same layout.
    const auto op_bytes = 0x400u + c.ports * 16u;
    const auto rt_bytes = 0x20u + c.interrupters * 32u;
    const auto db_bytes = (c.slots + 1u) * 4u;
    if (c.version < 0x100 || c.operation < 0x20 || (c.operation & 3) || !c.slots || !c.ports ||
        !c.interrupters || !within(c.operation, op_bytes, io.bytes) || c.runtime < c.operation ||
        !within(c.runtime, rt_bytes, io.bytes) || c.doorbells < c.operation ||
        !within(c.doorbells, db_bytes, io.bytes) ||
        overlap(c.operation, op_bytes, c.runtime, rt_bytes) ||
        overlap(c.operation, op_bytes, c.doorbells, db_bytes) ||
        overlap(c.runtime, rt_bytes, c.doorbells, db_bytes) ||
        (c.extended && (c.extended < 0x20 || !within(c.extended, 4, io.bytes))))
        return false;
    uint32_t pages;
    if (!read(io, c.operation + 8, pages) || !(pages & 1))
        return false; // Current allocator and ring backing use 4-KiB pages.
    output = c;
    return true;
}
}
