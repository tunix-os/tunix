// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "kernel/include/kernel/virtio_pci.hpp"
#include <assert.h>
#include <stdio.h>
#include <initializer_list>
#include <string.h>
using namespace kernel::device::virtio;

void put(uint8_t* p, uint32_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        p[i] = uint8_t(v >> (i * 8));
}

void fixture(uint8_t (&c)[256]) {
    memset(c, 0, sizeof(c));
    put(c, 0x10411af4, 4);
    c[6] = 16;
    c[0x34] = 0x40;
    for (unsigned i = 0; i < 4; ++i) {
        auto* p = c + 0x40 + 24 * i;
        p[0] = 9;
        p[1] = i == 3 ? 0xa0 : 0x40 + 24 * (i + 1);
        p[2] = i == 1 ? 20 : 16;
        p[3] = i + 1;
        p[4] = 4;
        put(p + 8, i == 1 ? 0x3000 : i == 2 ? 0x1000 : i == 3 ? 0x2000 : 0, 4);
        put(p + 12, 4096, 4);
        if (i == 1)
            put(p + 16, 4, 4);
    }
    c[0xa0] = 0x11;
    put(c + 0xa2, 33, 2);
    put(c + 0xa4, 1, 4);
    put(c + 0xa8, 0x801, 4);
}

// Q35 virtio-vga config-space capability chain captured before firmware setup.
// BAR 2 also contains VGA registers. Only its final notify page is delegable.
static void qemu_gpu_layout() {
    uint8_t config[256]{};
    put(config, 0x10501af4, 4);
    config[6] = 16;
    config[0x34] = 0x98;
    const uint8_t capabilities[] = {
        9,  0, 16, 1, 2, 0, 0, 0,  0,  16, 0, 0,  0, 8,  0,   0, 9,  64, 16, 3,   2,  0, 0, 0, 0,
        24, 0, 0,  0, 8, 0, 0, 9,  80, 16, 4, 2,  0, 0,  0,   0, 32, 0,  0,  0,   16, 0, 0, 9, 96,
        20, 2, 2,  0, 0, 0, 0, 48, 0,  0,  0, 16, 0, 0,  4,   0, 0,  0,  9,  112, 20, 5, 0, 0, 0,
        0,  0, 0,  0, 0, 0, 0, 0,  0,  0,  0, 0,  0, 17, 132, 2, 0,  4,  0,  0,   0,  4, 8, 0, 0};
    memcpy(config + 0x40, capabilities, sizeof(capabilities));
    Bar bars[6]{};
    bars[2] = {16384, true};
    bars[4] = {4096, true};
    Layout gpu{};
    assert(parse(config, bars, gpu, Function::gpu));
    assert(gpu.notify.bar == 2 && gpu.notify.offset == 0x3000 && gpu.vectors == 3);
    assert(reviewed_gpu_layout(gpu) && !reviewed_modern_layout(gpu));
    gpu.notify_multiplier = 8;
    uint32_t doorbell;
    assert(reviewed_gpu_layout(gpu) && notify_offset(gpu, 3, doorbell) && doorbell == 24);
    // With host memory the device moves MSI-X to a different BAR. Exercise
    // both high offset and high length. Never truncate a large shared BAR.
    config[0x9c] = config[0xa0] = 1;
    bars[1] = bars[4];
    bars[4] = {1ull << 33, true, 1ull << 36};
    auto* cap = config + 0xa4;
    config[0x99] = 0xa4;
    cap[0] = 9;
    cap[1] = 0x84;
    cap[2] = 24;
    cap[3] = 8;
    cap[4] = 4;
    cap[5] = 1;
    cap[16] = cap[20] = 1;
    assert(parse(config, bars, gpu, Function::gpu) && reviewed_gpu_layout(gpu));
    assert(gpu.host_base == bars[4].base + (1ull << 32) && gpu.host_bytes == (1ull << 32));
    // Valid generic SHM locations must still respect the backend's VGA ownership.
    bars[0] = bars[4];
    cap[4] = 0;
    Layout non_vga{};
    assert(parse(config, bars, non_vga, Function::gpu) && !reviewed_gpu_layout(non_vga));
    bars[0] = {};
    cap[4] = 4;
    cap[12] = 1;
    assert(!parse(config, bars, gpu, Function::gpu));
    cap[16] = cap[20] = cap[12] = 0;
    cap[13] = 16;
    bars[1].base = bars[2].base = 1ull << 32;
    for (auto bar : {1, 2}) {
        cap[4] = bar;
        assert(!parse(config, bars, gpu, Function::gpu));
    }
    gpu.common.offset = 0; // VGA registers at the start of BAR2 must remain private.
    assert(!reviewed_gpu_layout(gpu));
}

int main() {
    // Standard MSI-X on a device without any virtio capabilities. The table
    // crosses a page boundary and the pending bits live in a different BAR.
    uint8_t config[256]{};
    config[0x60] = 0x11;
    put(config + 0x62, 127, 2);
    put(config + 0x64, 0xff8 | 3, 4);
    put(config + 0x68, 1, 4);
    Bar owned[6]{};
    owned[3] = {8192, true};
    owned[1] = {4096, true};
    uint16_t vectors;
    Region table, pending;
    assert(kernel::pci::message_table::decode(config, 0x60, owned, vectors, table, pending));
    assert(vectors == 128 && table.offset == 0xff8 && table.bytes == 2048 && pending.bar == 1);
    owned[3].bytes = 4096;
    assert(!kernel::pci::message_table::decode(config, 0x60, owned, vectors, table, pending));
    qemu_gpu_layout();
    uint8_t c[256];
    Bar bars[6]{};
    bars[4] = {16384, true};
    bars[1] = {4096, true};
    Layout layout{};
    fixture(c);
    assert(parse(c, bars, layout) && layout.notify.offset == 0x3000);
    assert(reviewed_modern_layout(layout));
    put(c + 2, 0x1050, 2);
    assert(!parse(c, bars, layout));
    assert(parse(c, bars, layout, Function::gpu));
    put(c + 0x40 + 3 * 24 + 12, 12, 4);
    assert(!parse(c, bars, layout, Function::gpu));
    fixture(c);
    auto changed = layout;
    changed.notify_multiplier = 0;
    assert(!reviewed_modern_layout(changed));
    changed = layout;
    changed.common.offset = 4;
    assert(!reviewed_modern_layout(changed));
    uint32_t offset;
    assert(notify_offset(layout, 1023, offset) && offset == 4092);
    assert(!notify_offset(layout, 1024, offset));
    for (unsigned problem = 0; problem < 15; ++problem) {
        fixture(c);
        switch (problem) {
        case 0:
            c[0] = 0;
            break;
        case 1:
            c[0x41] = 0x40;
            break; // Cycle.
        case 2:
            c[0x41] = 0xff;
            break;
        case 3:
            c[0x42] = 255;
            break;
        case 4:
            c[0x44] = 5;
            break;
        case 5:
            put(c + 0x48, UINT32_MAX, 4);
            break;
        case 6:
            put(c + 0x58 + 8, 64, 4);
            put(c + 0x58 + 12, 2, 4);
            break;
        case 7:
            c[0x58 + 3] = 1;
            break; // Conflicting capabilities.
        case 8:
            c[0x58 + 2] = 16;
            break;
        case 9:
            c[0x40 + 24 * 3 + 1] = 0x44;
            break;
        }
        if (problem == 10)
            put(c + 0xa4, 0x3004, 4); // Notify page aliases MSI-X table.
        if (problem == 11)
            put(c + 0xa8, 0x3004, 4); // Or its pending-bit array.
        if (problem == 12)
            put(c + 0xa8, 1, 4); // Table/PBA overlap.
        if (problem == 13)
            c[0xa0] = 0; // No validated MSI-X capability.
        if (problem == 14)
            put(c + 0x40 + 3 * 24 + 8, 0, 4); // Device config aliases common registers.
        Layout unchanged = layout;
        assert(!parse(c, bars, unchanged));
        assert(unchanged.notify.offset == layout.notify.offset);
    }
    Features selected;
    const auto base = modern | platform | mac;
    assert(!negotiate(base & ~platform, 16, 16, selected));
    assert(negotiate(base, 0, 16, selected) && selected.pairs == 1);
    assert(negotiate(UINT64_MAX, 8, 16, selected) && selected.pairs == 8 &&
           selected.accepted == (base | status | control_queue | multiqueue));
    assert(negotiate(UINT64_MAX, 1, 16, selected) && selected.pairs == 1 &&
           !(selected.accepted & multiqueue));
    assert(!negotiate(UINT64_MAX, 0, 16, selected));
    assert(!negotiate(UINT64_MAX, 32769, 16, selected));
    assert(negotiate(UINT64_MAX, 64, 32, selected) && selected.pairs == 32);
    assert(negotiate(UINT64_MAX, 511, 511, selected) && selected.pairs == 511);
    assert(negotiate(UINT64_MAX, 512, 32, selected) && selected.pairs == 1 &&
           !(selected.accepted & multiqueue));
    assert(!negotiate(UINT64_MAX, 512, 512, selected));
    puts(
        "virtio PCI: bounded capability walk, mapping separation and protected feature negotiation passed");
}
