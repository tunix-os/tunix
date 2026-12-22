// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "hid/keyboard.hpp"

namespace input {
using Emit = bool (*)(void*, const uint8_t*, size_t);

// One seat merges keys from all keyboard interfaces before applying modifiers.
// Repeated hardware reports do not repeat characters; one monotonic timer does.
class Layout {
public:
    bool update(const hid::Keys&, uint64_t now, Emit, void*);

    uint64_t repeat_deadline() const {
        return repeat_ ? next_ : UINT64_MAX;
    }

    bool tick(uint64_t now, Emit, void*);
    void reset();

    void synchronize(const hid::Keys& keys) {
        keys_ = keys;
        repeat_ = 0;
    }

    // Optional trusted seat action; applications never receive this chord.
    bool (*switch_console)(void*, unsigned) = nullptr;

    uint8_t leds() const {
        return locks_;
    }

private:
    hid::Keys keys_;
    uint8_t locks_ = 0, repeat_ = 0;
    uint64_t next_ = 0;
    int console_action(unsigned usage) const;
    bool emit(unsigned usage, Emit, void*);
};
}
