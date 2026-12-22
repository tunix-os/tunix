// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include <kernel/ps2_keys.hpp>
#include <cassert>
#include <cstdio>

using kernel::keyboard::KeyState;

int main() {
    KeyState state;
    uint8_t bytes[8];
    assert(state.feed(0x1c));
    state.report(bytes);
    assert(bytes[2] == 4);
    assert(!state.feed(0x1c)); // Hardware typematic is not an extra press.
    assert(state.feed(0x12));
    state.report(bytes);
    assert(bytes[0] == 2);
    assert(!state.feed(0xf0) && state.feed(0x1c));
    state.report(bytes);
    assert(bytes[2] == 0);

    // Navigation reaches the same userspace layout as a USB HID keyboard.
    // Prefixes/release can arrive in separate IRQ batches without a false key.
    struct Navigation {
        uint8_t scan, usage;
    };

    for (auto key : {Navigation{0x75, 82},
                     {0x72, 81},
                     {0x6b, 80},
                     {0x74, 79},
                     {0x6c, 74},
                     {0x69, 77},
                     {0x7d, 75},
                     {0x7a, 78},
                     {0x70, 73},
                     {0x71, 76}}) {
        state.reset();
        assert(!state.feed(0xe0) && state.feed(key.scan));
        state.report(bytes);
        assert(bytes[2] == key.usage);
        assert(!state.feed(0xe0) && !state.feed(0xf0) && state.feed(key.scan));
        state.report(bytes);
        assert(bytes[2] == 0);
    }
    state.reset();
    assert(!state.feed(0xe0) && !state.feed(0x12));
    assert(!state.feed(0xe0) && state.feed(0x7c));
    state.report(bytes);
    assert(!bytes[0] && bytes[2] == 70);
    assert(!state.feed(0xe0) && !state.feed(0xf0) && state.feed(0x7c));
    assert(!state.feed(0xe0) && !state.feed(0xf0) && !state.feed(0x12));
    state.report(bytes);
    assert(!bytes[0] && !bytes[2]);
    assert(state.feed(0x11) && state.feed(0x84));
    state.report(bytes);
    assert(bytes[0] == 4 && bytes[2] == 70);
    assert(!state.feed(0xf0) && state.feed(0x84));

    // All function keys preserve their USB HID identities, including the
    // trusted Alt-F1..F4 switch chords interpreted only by input-srv.
    constexpr uint8_t functions[]{0x05, 0x06, 0x04, 0x0c, 0x03, 0x0b,
                                  0x83, 0x0a, 0x01, 0x09, 0x78, 0x07};
    for (unsigned i = 0; i < sizeof(functions); ++i) {
        state.reset();
        assert(state.feed(functions[i]));
        state.report(bytes);
        assert(bytes[2] == 58 + i);
        assert(!state.feed(0xf0) && state.feed(functions[i]));
        state.report(bytes);
        assert(!bytes[2]);
    }
    state.reset();
    for (auto code : {0x1c, 0x32, 0x21, 0x23, 0x24, 0x2b, 0x34})
        assert(state.feed(code));
    state.report(bytes);
    for (unsigned i = 2; i < 8; ++i)
        assert(bytes[i] == 1);
    assert(!state.feed(0xf0) && state.feed(0x34));
    state.report(bytes);
    assert(bytes[2] == 4 && bytes[7] == 9);
    state.reset();
    for (unsigned n = 0; n < 256; ++n)
        state.feed(n);
    state.report(bytes);
    puts("PASS: PS/2 normalized keys, navigation, modifiers, typematic suppression and rollover");
}
