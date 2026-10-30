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
    puts("PASS: xHCI input contexts, both strides, reserved fields and route bounds");
}
