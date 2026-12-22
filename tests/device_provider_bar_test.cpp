// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_provider.hpp>
#include <assert.h>
#include <stdio.h>
using kernel::device::Provider;

int main() {
    kernel::pci::Function f{};
    Provider p{};
    p.register_bytes = 128 * 1024;
    p.kernel_pages = 32;
    f.bars[0] = 0xf0000000;
    uint64_t address = 99;
    assert(p.register_address(f, address) && address == 0xf0000000);
    f.bars[0] |= 8;
    assert(!p.register_address(f, address));
    f.bars[0] = 0;
    p.register_bar = 4;
    p.register_wide = p.register_prefetch = true;
    p.register_bytes = 16384;
    p.kernel_pages = 4;
    f.bars[4] = 0x20000c;
    f.bars[5] = 1;
    assert(p.register_address(f, address) && address == 0x100200000ull);
    kernel::pci::DeviceAcquisition acquired{};
    acquired.count = 1;
    auto& extent = acquired.extents[0];
    extent = {{address, address + 65536}, 4, false, true, true};
    assert(p.accepts_register_extent(acquired, address));
    extent.range.end = address + 4096;
    assert(!p.accepts_register_extent(acquired, address));
    extent.range.end = address + p.register_bytes;
    acquired.extents[1] = extent;
    ++acquired.count;
    assert(!p.accepts_register_extent(acquired, address));
    f.bars[4] = 0x20080c;
    assert(!p.register_address(f, address));
    f.bars[4] = 0x20000d;
    assert(!p.register_address(f, address));
    f.bars[4] = 0x20000c;
    p.register_bar = 5;
    assert(!p.register_address(f, address));
    p.register_wide = false;
    f.bars[5] = 0x300008;
    assert(!p.register_address(f, address)); // Upper word is not a second BAR.
    p.register_bar = 4;
    p.register_wide = true;
    f.bars[4] = 0xfffff00c;
    f.bars[5] = UINT32_MAX;
    assert(!p.register_address(f, address)); // Full resource extent overflows.
    puts(
        "device provider: explicit BAR shape, high address, alignment and upper-word rejection passed");
}
