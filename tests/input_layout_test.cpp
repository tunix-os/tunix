// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/input/layout.hpp"
#include <cassert>
#include <string>
#include <cstdio>
#include <tunix/input_ring.h>
using namespace input;

bool emit(void* context, const uint8_t* data, size_t bytes) {
    static_cast<std::string*>(context)->append(reinterpret_cast<const char*>(data), bytes);
    return true;
}

int main() {
    Layout layout;
    hid::Keys keys;
    std::string text;
    keys.set(4);
    assert(layout.update(keys, 0, emit, &text) && text == "a");
    assert(layout.update(keys, 1, emit, &text) && text == "a");
    assert(layout.repeat_deadline() == 500000000);
    assert(layout.tick(499999999, emit, &text) && text == "a");
    assert(layout.tick(500000000, emit, &text) && text == "aa");
    assert(layout.tick(9000000000, emit, &text) && text == "aaa");
    assert(layout.update({}, 9000000001, emit, &text));
    keys = {};
    keys.set(57);
    assert(layout.update(keys, 0, emit, &text) && layout.leds() == 2);
    assert(layout.update({}, 0, emit, &text));
    keys = {};
    keys.set(4);
    assert(layout.update(keys, 0, emit, &text) && text.back() == 'A');
    layout.reset();
    keys.set(0xe1);
    assert(layout.update(keys, 0, emit, &text) && text.back() == 'a');
    layout.reset();
    keys = {};
    keys.set(6);
    keys.set(0xe0);
    assert(layout.update(keys, 0, emit, &text) && text.back() == 3);
    layout.reset();
    keys = {};
    keys.set(82);
    assert(layout.update(keys, 0, emit, &text) && text.ends_with("\033[A"));
    layout.reset();
    assert(layout.repeat_deadline() == UINT64_MAX);
    auto size = text.size();
    assert(layout.tick(9000000000, emit, &text) && text.size() == size);
    layout.reset();
    keys = {};
    keys.set(59);
    assert(layout.update(keys, 0, emit, &text) && text.ends_with("\033OQ"));
    layout.reset();
    keys = {};
    keys.set(67);
    assert(layout.update(keys, 0, emit, &text) && text.ends_with("\033[21~"));
    layout.reset();
    unsigned selected = 99;
    layout.switch_console = [](void* context, unsigned index) {
        *static_cast<unsigned*>(context) = index;
        return true;
    };
    keys = {};
    keys.set(0xe2);
    keys.set(61);
    assert(layout.update(keys, 0, emit, &selected) && selected == 3);
    // A repeated key report does not create a second seat transition.
    selected = 99;
    assert(layout.update(keys, 1, emit, &selected) && selected == 99);
    assert(layout.repeat_deadline() == UINT64_MAX);
    layout.reset();
    keys = {};
    keys.set(0xe2);
    keys.set(69);
    assert(layout.update(keys, 0, emit, &selected) && selected == 11);
    layout.reset();
    keys = {};
    keys.set(0xe2);
    keys.set(80);
    assert(layout.update(keys, 0, emit, &selected) && selected == TU_INPUT_VT_PREVIOUS);
    assert(layout.repeat_deadline() == UINT64_MAX);
    layout.reset();
    keys = {};
    keys.set(0xe2);
    keys.set(79);
    assert(layout.update(keys, 0, emit, &selected) && selected == TU_INPUT_VT_NEXT);
    puts("PASS: merged-key US layout, locks, control signals, cursor keys and bounded repeat");
}
