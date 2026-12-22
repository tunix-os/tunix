// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_intx.hpp>

namespace kernel::pci {
PrtResult match_prt(const PrtEntry* entries, size_t count, Address target, uint8_t pin,
                    size_t& index) {
    if ((!entries && count) || pin > 3 || target.device > 31 || target.function > 7) {
        return PrtResult::invalid;
    }
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        const auto& e = entries[i];
        const auto device = e.address >> 16, function = e.address & 0xffff;
        if (device > 31 || (function > 7 && function != 0xffff) || e.pin > 3) {
            return PrtResult::invalid;
        }
        if (device == target.device && (function == target.function || function == 0xffff) &&
            e.pin == pin) {
            if (found)
                return PrtResult::invalid;
            found = true;
            index = i;
        }
    }
    return found ? PrtResult::found : PrtResult::absent;
}
}
