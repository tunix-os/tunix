// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "kernel/include/kernel/device_message.hpp"
#include <assert.h>
#include <stdio.h>
using kernel::device::MessageRegisters;

int main() {
    MessageRegisters msi;
    uint16_t control = 0x80, data = 0;
    uint32_t address[2]{};
    assert(!msi.initialize_msi(nullptr, address, &data));
    assert(msi.initialize_msi(&control, address, &data));
    assert(!msi.arm() && msi.masked());
    assert(!msi.program(0xfee00000, 65536) && !address[0]);
    assert(msi.program(0x1234fee00000ull, 0x8001));
    assert(address[0] == 0xfee00000 && address[1] == 0x1234 && data == 0x8001 && msi.masked());
    assert(msi.arm());
    assert(!msi.masked() && !msi.program(0, 0));
    msi.mask();
    assert(msi.masked() && msi.program(0xfee00000, 0x20));
    assert(!msi.initialize_msi(&control, address, &data));

    for (unsigned selected = 0; selected < 4; ++selected) {
        MessageRegisters msix;
        uint32_t table[16]{};
        uint16_t flags = 0x8003;
        assert(!msix.initialize_msix(&flags, table, 4, selected)); // Live unmasked function.
        flags = 3;
        assert(!msix.initialize_msix(&flags, table, 3, selected)); // Capability mismatch.
        assert(msix.initialize_msix(&flags, table, 4, selected));
        for (unsigned i = 0; i < 4; ++i)
            assert(table[i * 4 + 3] == 1);
        assert(msix.program(0xabcfee00010ull, 0x10080));
        assert(table[selected * 4] == 0xfee00010 && table[selected * 4 + 1] == 0xabc &&
               table[selected * 4 + 2] == 0x10080 && msix.masked());
        assert(msix.arm());
        assert(!msix.masked() && flags == 0x8003 && !msix.program(0, 0));
        for (unsigned i = 0; i < 4; ++i)
            assert(table[i * 4 + 3] == unsigned(i != selected));
        msix.mask();
        assert(msix.masked() && msix.program(0xfee00000, 123));
    }
    puts(
        "device message: masked MSI/MSI-X publication, width checks and unrelated-vector isolation passed");
}
