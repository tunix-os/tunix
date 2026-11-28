#include "kernel/include/kernel/virtio_pci.hpp"
#include <assert.h>
#include <stdio.h>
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

int main() {
    uint8_t c[256];
    Bar bars[6]{};
    bars[4] = {16384, true};
    bars[1] = {4096, true};
    Layout layout{};
    fixture(c);
    assert(parse(c, bars, layout) && layout.notify.offset == 0x3000);
    assert(reviewed_net_layout(layout));
    auto changed = layout;
    changed.notify_multiplier = 0;
    assert(!reviewed_net_layout(changed));
    changed = layout;
    changed.common.offset = 4;
    assert(!reviewed_net_layout(changed));
    uint32_t offset;
    assert(notify_offset(layout, 1023, offset) && offset == 4092);
    assert(!notify_offset(layout, 1024, offset));
    for (unsigned problem = 0; problem < 14; ++problem) {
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
