// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdint.h>

namespace {
struct Drop {
    int& counter;

    ~Drop() {
        ++counter;
    }
};
}

// Keep both languages' exceptions inside their respective ABI boundaries.
// The callback performs a Rust unwind nested below a live C++ stack frame.
extern "C" int tunix_cpp_callback(int (*callback)(int)) noexcept {
    int counter = 0;
    try {
        Drop guard{counter};
        throw callback(41);
    } catch (int answer) {
        return counter == 1 ? answer : -1;
    }
}
