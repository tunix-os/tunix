#include <kernel/usb/xhci_port.hpp>
#include "../../handoff/internal.hpp"

namespace kernel::usb::xhci {
Speed speed(const PortProtocol& p, uint8_t id) {
    if (!id || id > 15 || p.major != 2)
        return Speed::unknown;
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
    const auto start = io.now(io.registers.context);
    for (unsigned budget = 0; budget < 100000; ++budget) {
        if (!read(io.registers, at, status) || !(status & 1) || (status & 8))
            return false;
        if (!(status & 16) && (status & 2) && (status & (1u << 21))) {
            // Acknowledge only Reset Change. Enumeration consumes connect and
            // link changes separately, including any disconnect during recovery.
            return io.write(io.registers.context, at, (status & preserve) | (1u << 21));
        }
        const auto now = io.now(io.registers.context);
        if (now < start || now - start >= 250000000)
            return false;
        io.pause(io.registers.context);
    }
    return false;
}
}
