// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_context.hpp>
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel::usb::xhci;

int main() {
    alignas(64) uint32_t words[1024];
    for (bool wide : {false, true}) {
        const auto stride = wide ? 16 : 8;
        for (auto& w : words)
            w = 0xfeedface;
        assert(address_context(words, sizeof(words), wide, {0x32, 3, 3, 1, 2}, 0x123450000ull, 64));
        assert(words[0] == 0 && words[1] == 3);
        assert(words[stride] == (0x32 | (3u << 20) | (1u << 27)));
        assert(words[stride + 1] == 3u << 16 && words[stride + 2] == 0x201);
        assert(words[2 * stride + 1] == ((64u << 16) | (4u << 3) | 6));
        assert(words[2 * stride + 2] == 0x23450001);
        assert(words[2 * stride + 3] == 1 && words[2 * stride + 4] == 8);
        assert(words[33 * stride] == 0xfeedface); // No write beyond input context.
        for (unsigned i = 3 * stride; i < 33u * stride; ++i)
            assert(!words[i]);
        assert(!address_context(words, sizeof(words), wide, {0x302, 3, 3}, 0x1000, 64));
        assert(!address_context(words, sizeof(words), wide, {0, 0, 3}, 0x1000, 64));
        assert(!address_context(words, sizeof(words), wide, {0, 3, 0}, 0x1000, 64));
        assert(!address_context(words, sizeof(words), wide, {0, 3, 3, 1, 0}, 0x1000, 64));
        assert(!address_context(words, sizeof(words), wide, {0, 3, 3}, 0x1001, 64));
        assert(!address_context(words, sizeof(words), wide, {0, 3, 3}, 0x1000, 63));
        assert(!address_context(words, 33 * stride * 4 - 1, wide, {0, 3, 3}, 0x1000, 64));
    }
    alignas(64) uint32_t slot[16]{0x08300000, 3u << 16, 0, 0xffffffff};
    assert(interrupt_context(words, sizeof(words), false, slot, Speed::high, {0x81, 3, 4, 8},
                             0x10000));
    assert(words[1] == 9 && words[8] == ((3u << 20) | (3u << 27)));
    assert(words[11] == 0); // Output slot state/address must not become input.
    assert(words[32] == 3u << 16 && words[36] == (8u | (8u << 16)));
    assert(interrupt_context(words, sizeof(words), true, slot, Speed::full, {0x81, 3, 10, 8},
                             0x10000));
    assert(words[64] == 6u << 16); // Floor(log2(10ms * 8 microframes)).
    assert(!interrupt_context(words, sizeof(words), true, slot, Speed::low, {0x81, 3, 10, 64},
                              0x10000));
    assert(!interrupt_context(words, sizeof(words), true, slot, Speed::high, {0x81, 3, 17, 8},
                              0x10000));
    puts("PASS: xHCI input contexts, both strides, reserved fields and route bounds");
}
