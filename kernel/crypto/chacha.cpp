// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// ChaCha20 round construction reference: OpenBSD LibreSSL chacha-merged.c,
// ca66f509c660038c9c498650d232ce8d0fa5d470 (D. J. Bernstein, public domain).
// Tunix's stream-only form uses FreeBSD Fortuna's 128-bit counter convention.
#include <kernel/fortuna.hpp>

namespace kernel::crypto {
namespace {
uint32_t rotate(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32 - n));
}

void quarter(uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    a += b;
    d = rotate(d ^ a, 16);
    c += d;
    b = rotate(b ^ c, 12);
    a += b;
    d = rotate(d ^ a, 8);
    c += d;
    b = rotate(b ^ c, 7);
}
}

void chacha_scalar(const uint8_t key[32], Counter counter, uint8_t* out, size_t bytes) {
    uint32_t initial[16]{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (unsigned i = 0; i < 8; ++i)
        for (unsigned j = 0; j < 4; ++j)
            initial[i + 4] |= uint32_t(key[i * 4 + j]) << (j * 8);
    while (bytes) {
        initial[12] = uint32_t(counter.low);
        initial[13] = uint32_t(counter.low >> 32);
        initial[14] = uint32_t(counter.high);
        initial[15] = uint32_t(counter.high >> 32);
        uint32_t x[16];
        for (unsigned i = 0; i < 16; ++i)
            x[i] = initial[i];
        for (unsigned round = 0; round < 10; ++round) {
            quarter(x[0], x[4], x[8], x[12]);
            quarter(x[1], x[5], x[9], x[13]);
            quarter(x[2], x[6], x[10], x[14]);
            quarter(x[3], x[7], x[11], x[15]);
            quarter(x[0], x[5], x[10], x[15]);
            quarter(x[1], x[6], x[11], x[12]);
            quarter(x[2], x[7], x[8], x[13]);
            quarter(x[3], x[4], x[9], x[14]);
        }
        for (unsigned i = 0; i < 16; ++i)
            x[i] += initial[i];
        const auto count = bytes < 64 ? bytes : 64;
        for (size_t i = 0; i < count; ++i)
            out[i] = uint8_t(x[i / 4] >> ((i % 4) * 8));
        wipe(x, sizeof(x));
        out += count;
        bytes -= count;
        counter.add(1);
    }
    wipe(initial, sizeof(initial));
}
}
