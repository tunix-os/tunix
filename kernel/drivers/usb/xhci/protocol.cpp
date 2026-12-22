// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_protocol.hpp>
#include "../../handoff/internal.hpp"

namespace kernel::usb::xhci {
bool protocols(device::ControllerReader io, const Capability& c, Protocols& output) {
    output = {};
    if (!c.ports || c.ports > 255 || !c.extended)
        return false;
    Protocols parsed;
    if (!parsed.ports.allocate(c.ports))
        return false;
    uint32_t at = c.extended;
    using device::handoff::read;
    while (at) {
        uint32_t header;
        if (!read(io, at, header))
            return false;
        const auto next_delta = ((header >> 8) & 255) * 4;
        uint32_t used = 4;
        if ((header & 255) == 2) {
            uint32_t name, range, slot;
            if (io.bytes - at < 16 || !read(io, at + 4, name) || !read(io, at + 8, range) ||
                !read(io, at + 12, slot) || name != 0x20425355 || (slot & ~31u))
                return false;
            const unsigned first = range & 255, count = (range >> 8) & 255;
            PortProtocol p;
            p.major = header >> 24;
            p.minor = header >> 16;
            p.slot_type = slot;
            p.speed_count = range >> 28;
            used = 16 + p.speed_count * 4;
            if (used > io.bytes - at || !p.major || !first || first > c.ports ||
                count > c.ports - first + 1)
                return false;
            for (unsigned i = 0; i < p.speed_count; ++i) {
                if (!read(io, at + 16 + i * 4, p.speeds[i]) || !(p.speeds[i] & 15))
                    return false;
            }
            for (unsigned i = first - 1; i < first - 1 + count; ++i) {
                if (parsed.ports[i].major)
                    return false;
                parsed.ports[i] = p;
            }
        }
        // Next pointers are forward dword deltas, never absolute addresses.
        // Check addition even for an unrecognized capability before following.
        if (next_delta && (next_delta < used || at > UINT32_MAX - next_delta))
            return false;
        at = next_delta ? at + next_delta : 0;
    }
    // MaxPorts bounds the PORTSC array. Firmware can leave holes between
    // protocol ranges. Enumeration skips unassigned ports (major zero).
    bool supported = false;
    for (unsigned p = 0; p < c.ports; ++p)
        supported |= parsed.ports[p].major == 2 || parsed.ports[p].major == 3;
    if (!supported)
        return false;
    output.ports = static_cast<OwnedArray<PortProtocol>&&>(parsed.ports);
    return true;
}
}
