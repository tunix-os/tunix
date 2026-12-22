// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>

namespace kernel::pci {
struct IntxRoute {
    uint32_t gsi = 0;
    bool low = true;
};

// Pin is zero-based (INTA=0). Function 0xffff in _PRT denotes all functions.
struct PrtEntry {
    uint32_t address, index;
    uintptr_t source;
    uint8_t pin;
};
enum class PrtResult { absent, found, invalid };
PrtResult match_prt(const PrtEntry*, size_t, Address, uint8_t pin, size_t& index);

constexpr uint8_t swizzle_intx(uint8_t pin, uint8_t device) {
    return (pin + device) & 3;
}

// Read-only AML/configuration resolution. Ordinary thread, live interpreter.
// Assigned, enabled link devices only; no guessed IRQs or implicit _SRS writes.
bool resolve_intx(const Inventory&, Config, size_t function, IntxRoute&);
}
