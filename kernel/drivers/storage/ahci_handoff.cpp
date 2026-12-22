// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../handoff/internal.hpp"
#include <kernel/ahci_protocol.hpp>

namespace kernel::device {
using namespace handoff;

bool stop_ahci(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    uint32_t ghc, ports, cap2;
    // PI uses every bit on a 32-port controller. GHC and CAP2 still
    // detect inaccessible MMIO before we publish the first write.
    constexpr auto bitmap = AllOnes::valid_bitmap;
    if (!valid(io) || !t.sample(4, ghc) || !t.sample(0x0c, ports, bitmap) ||
        !t.sample(0x24, cap2) || !(ghc & (1u << 31)) || (ghc & 1))
        return t.fail(StopError::invalid);
    if (ahci::port_register_bytes(ports) > io.registers.bytes)
        return t.fail(StopError::invalid);
    if (cap2 & 1) {
        uint32_t bios;
        // BOHC.OOC is write-one-to-clear. Request OS ownership without
        // acknowledging an ownership change on behalf of the firmware.
        if (!t.sample(0x28, bios) || !t.write(0x28, (bios & ~8u) | 2) ||
            !t.poll(0x28, 0x13, 2, 0, 2500000000ull))
            return false;
    }
    if (!t.write(4, ghc & ~2u) || !t.poll(4, 2, 0, 1, 500000000))
        return false;
    for (unsigned i = 0; i < 32; ++i) {
        if (!(ports & (1u << i)))
            continue;
        const unsigned base = 0x100 + i * 0x80, cmd = base + 0x18;
        uint32_t value;
        // No new submissions after ownership. Let NCQ and ordinary commands
        // finish before stopping command-list and FIS receive DMA in order.
        if (!t.write(base + 0x14, 0) ||
            !t.poll(base + 0x38, UINT32_MAX, 0, 0, 5000000000ull, bitmap) ||
            !t.poll(base + 0x34, UINT32_MAX, 0, 0, 5000000000ull, bitmap) ||
            !t.sample(cmd, value) || !t.write(cmd, value & ~1u) ||
            !t.poll(cmd, 0x8001, 0, 0, 500000000) || !t.sample(cmd, value) ||
            !t.write(cmd, value & ~0x10u) || !t.poll(cmd, 0xc011, 0, 0, 500000000))
            return false;
    }
    return t.done();
}
}
