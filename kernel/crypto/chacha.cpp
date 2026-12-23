// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fortuna.hpp>
#include "chacha_core.hpp"

namespace kernel::crypto {
void chacha_scalar(const uint8_t key[32], Counter counter, uint8_t* out, size_t bytes) {
    // x86 words already have the stream's little-endian layout. Load the
    // whole key first because Fortuna rekeys into the key buffer itself.
    uint32_t initial[16];
    __builtin_memcpy(initial, chacha::constants, sizeof(chacha::constants));
    __builtin_memcpy(initial + 4, key, 32);
    while (bytes) {
        initial[12] = uint32_t(counter.low);
        initial[13] = uint32_t(counter.low >> 32);
        initial[14] = uint32_t(counter.high);
        initial[15] = uint32_t(counter.high >> 32);
        uint32_t x[16];
        chacha::block(initial, x);
        const auto count = bytes < sizeof(x) ? bytes : sizeof(x);
        __builtin_memcpy(out, x, count);
        wipe(x, sizeof(x));
        out += count;
        bytes -= count;
        counter.add(1);
    }
    wipe(initial, sizeof(initial));
}
}
