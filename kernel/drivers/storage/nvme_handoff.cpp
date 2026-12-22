// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../handoff/internal.hpp"

namespace kernel::device {
using namespace handoff;

bool inspect_nvme(ControllerReader io, NvmeState& output) {
    NvmeState s;
    if (!read(io, 0, s.capability_low) || !read(io, 4, s.capability_high) ||
        !read(io, 8, s.version) || !read(io, 0x14, s.command) || !read(io, 0x1c, s.status))
        return false;
    if (!s.capability_low || s.version < 0x10000)
        return false;
    output = s;
    return true;
}

bool stop_nvme(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    NvmeState s;
    if (!valid(io) || !inspect_nvme(io.registers, s))
        return t.fail(StopError::invalid);
    if ((s.status & 2) || (s.command & (3u << 14)) == (3u << 14))
        return t.fail(StopError::fatal);
    if (!(s.command & 1)) {
        if (s.status & 1)
            return t.fail(StopError::changed);
        return t.done();
    }
    if (!(s.status & 1) || (s.command & (3u << 14)) == (2u << 14))
        return t.fail(StopError::changed); // No adoption of an abrupt shutdown.
    // Normal shutdown completes media processing before clearing EN. PCI MSI-X
    // is masked separately by the owning provider; INTMS alone cannot mask it.
    const auto shutdown = (s.command & ~(3u << 14)) | (1u << 14);
    if (!t.write(0x14, shutdown) || !t.poll(0x1c, (3u << 2) | (1u << 6), 2u << 2, 2, 5000000000ull))
        return false;
    uint32_t command;
    if (!t.sample(0x14, command) || command != shutdown)
        return result.error != StopError::none ? false : t.fail(StopError::changed);
    if (!t.write(0x14, command & ~1u))
        return false;
    // CAP.TO bounds the controller disable transition in 500-ms units. Bound
    // our initial provider to at most five seconds; timeout retains everything.
    uint64_t timeout = (uint64_t((s.capability_low >> 24) & 255) + 1) * 500000000ull;
    if (timeout > 5000000000ull)
        timeout = 5000000000ull;
    if (!t.poll(0x1c, 1, 0, 2, timeout) || !t.sample(0x14, command))
        return false;
    if (command & 1)
        return t.fail(StopError::changed);
    return t.done();
}
}
