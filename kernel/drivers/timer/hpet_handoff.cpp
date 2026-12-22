// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../handoff/internal.hpp"

namespace kernel::device {
using namespace handoff;

bool stop_hpet_interrupts(ControllerControl io, ControllerStop& result) {
    if (result.state != StopState::empty)
        return false;
    Transition t{io, result};
    uint32_t capability, period;
    if (!io.write || !read(io.registers, 0, capability) || !read(io.registers, 4, period) ||
        !(capability & 255) || !period || period > 100000000)
        return t.fail(StopError::invalid);
    const uint32_t count = ((capability >> 8) & 31) + 1;
    if (io.registers.bytes < 0x100 + (count - 1) * 0x20 + 4)
        return t.fail(StopError::invalid);

    // IA-PC HPET 1.0a section 2.3.8: INT_ENB_CNF gates both IOAPIC and
    // processor-message interrupts. FSB_EN_CNF selects the route; Intel
    // message-only timers may hardwire it to one. Do not try to clear it.
    // Use low-dword accesses to leave the upper capability bits untouched.
    // VAL_SET_CNF is an action bit: never echo a pending comparator reload.
    constexpr uint32_t interrupt_enable = 1u << 2, value_set = 1u << 6;
    for (uint32_t i = 0; i < count; ++i) {
        const auto offset = 0x100 + i * 0x20;
        uint32_t config;
        if (!t.sample(offset, config) || !t.write(offset, config & ~(interrupt_enable | value_set)))
            return false;
    }
    // Verify the complete set after the final write. Preserve the main counter,
    // general configuration, comparators and routes: a clock may still use HPET.
    for (uint32_t i = 0; i < count; ++i) {
        if (!t.sample(0x100 + i * 0x20, result.last_status))
            return false;
        if (result.last_status & interrupt_enable)
            return t.fail(StopError::changed);
    }
    return t.done();
}
}
