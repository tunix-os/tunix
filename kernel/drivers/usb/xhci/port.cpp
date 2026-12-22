// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_port.hpp>
#include "../../handoff/internal.hpp"

namespace kernel::usb::xhci {
Speed speed(const PortProtocol& p, uint8_t id) {
    if (!id || id > 15 || (p.major != 2 && p.major != 3))
        return Speed::unknown;
    if (p.major == 3) {
        if (!p.speed_count)
            return id == 4 || (p.minor >= 0x10 && id <= 7 && id >= 5) ? Speed::super
                                                                      : Speed::unknown;
        for (unsigned i = 0; i < p.speed_count; ++i)
            if ((p.speeds[i] & 15) == id)
                return Speed::super;
        return Speed::unknown;
    }
    if (!p.speed_count)
        return id == 1   ? Speed::full
               : id == 2 ? Speed::low
               : id == 3 ? Speed::high
                         : Speed::unknown;
    Speed result = Speed::unknown;
    bool seen = false;
    for (unsigned i = 0; i < p.speed_count; ++i) {
        const auto s = p.speeds[i];
        if ((s & 15) != id)
            continue;
        if (seen || (s & (3u << 6)))
            return Speed::unknown; // USB 2 requires a single symmetric rate.
        seen = true;
        uint64_t rate = s >> 16;
        for (unsigned e = 0; e < ((s >> 4) & 3); ++e)
            rate *= 1000;
        result = rate == 1500000     ? Speed::low
                 : rate == 12000000  ? Speed::full
                 : rate == 480000000 ? Speed::high
                                     : Speed::unknown;
    }
    return result;
}

uint32_t speed_kbps(const PortProtocol& p, uint8_t id, Speed rate) {
    switch (rate) {
    case Speed::low:
        return 1500;
    case Speed::full:
        return 12000;
    case Speed::high:
        return 480000;
    case Speed::super:
        break;
    default:
        return 0;
    }
    if (!p.speed_count)
        return id == 4 ? 5000000 : 0;
    uint32_t reported = 0;
    for (unsigned i = 0; i < p.speed_count; ++i) {
        const auto psi = p.speeds[i];
        if ((psi & 15) != id)
            continue;
        uint64_t value = psi >> 16;
        for (unsigned exp = (psi >> 4) & 3; exp; --exp)
            value *= 1000;
        value /= 1000;
        // The inventory has one field. Represent the lower signaling rate
        // when firmware reports separate RX and TX values for this ID.
        if (value && value <= UINT32_MAX && (!reported || value < reported))
            reported = value;
    }
    return reported;
}

bool reset_port(device::ControllerControl io, const Capability& c, unsigned port,
                uint32_t& status) {
    status = 0;
    if (!device::handoff::valid(io) || !port || port > c.ports)
        return false;
    const auto at = c.operation + 0x400 + (port - 1) * 16;
    uint32_t old;
    using device::handoff::read;
    constexpr uint32_t preserve = (1u << 9) | (3u << 14) | (7u << 25);
    if (!read(io.registers, at, old) || !(old & 1) || !(old & (1u << 9)) || (old & 8))
        return false;
    if (!io.write(io.registers.context, at, (old & preserve) | (1u << 4)))
        return false;
    device::handoff::PollDeadline deadline(io.now(io.registers.context), 250000000);
    for (;;) {
        if (!read(io.registers, at, status) || !(status & 1) || (status & 8))
            return false;
        if (!(status & 16) && (status & 2) && (status & (1u << 21))) {
            // Acknowledge only Reset Change. Enumeration consumes connect and
            // link changes separately, including any disconnect during recovery.
            return io.write(io.registers.context, at, (status & preserve) | (1u << 21));
        }
        if (deadline.expired(io.now(io.registers.context)))
            return false;
        io.pause(io.registers.context);
    }
}
}
