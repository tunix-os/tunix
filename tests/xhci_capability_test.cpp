// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_capability.hpp>
#include <initializer_list>
#include <cassert>
#include <cstdio>
using namespace kernel;

struct Fixture {
    uint32_t words[16384]{};

    Fixture() {
        words[0] = 0x1200080;
        words[1] = (12u << 24) | (8u << 8) | 32;
        words[2] = (3u << 27) | (2u << 21);
        words[4] = (0x2100u << 16) | 5;
        words[5] = 0x2000;
        words[6] = 0x1000;
        words[0x88 / 4] = 1;
    }

    device::ControllerReader io() {
        return {this, sizeof(words), [](void* p, uint32_t offset, uint32_t& value) {
                    assert(!(offset & 3) && offset < sizeof(words));
                    value = static_cast<Fixture*>(p)->words[offset / 4];
                    return true;
                }};
    }
};

int main() {
    Fixture f;
    usb::xhci::Capability c;
    assert(usb::xhci::inspect(f.io(), c));
    assert(c.slots == 32 && c.ports == 12 && c.interrupters == 8);
    assert(c.scratchpads == 67 && c.context64 && c.address64 && c.extended == 0x8400);
    f.words[0] = (0x130u << 16) | 0x80;
    assert(usb::xhci::inspect(f.io(), c) && c.version == 0x130);
    f.words[0] = (0x96u << 16) | 0x80;
    assert(!usb::xhci::inspect(f.io(), c));
    f.words[0] = (0x130u << 16) | 0x80;
    for (unsigned reg : {0u, 1u, 4u, 5u, 6u, 0x88u / 4}) {
        Fixture bad;
        bad.words[reg] = UINT32_MAX;
        assert(!usb::xhci::inspect(bad.io(), c) && !c.operation);
    }
    f.words[5] = 0x1000; // Doorbells overlapping runtime registers.
    assert(!usb::xhci::inspect(f.io(), c));
    Fixture short_bar;
    auto io = short_bar.io();
    io.bytes = 0x8400;
    assert(!usb::xhci::inspect(io, c));
    Fixture no_pages;
    no_pages.words[0x88 / 4] = 2;
    assert(!usb::xhci::inspect(no_pages.io(), c));
    puts("PASS: xHCI capability offsets, scratchpad counts, missing MMIO and aperture bounds");
}
