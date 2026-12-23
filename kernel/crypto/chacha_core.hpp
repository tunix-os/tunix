// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// ChaCha20 round construction reference: OpenBSD LibreSSL chacha-merged.c,
// ca66f509c660038c9c498650d232ce8d0fa5d470 (D. J. Bernstein, public domain).
#pragma once
#include <stdint.h>

namespace kernel::crypto::chacha {
inline constexpr uint32_t constants[]{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};

// A word can be a scalar or a vector of independent blocks. Keep all vector
// arithmetic inside the ISA-specific entry point, including in non-LTO builds.
template <class Word>
[[gnu::always_inline]] inline void quarter(Word& a, Word& b, Word& c, Word& d) {
    a += b;
    d ^= a;
    d = (d << 16) | (d >> 16);
    c += d;
    b ^= c;
    b = (b << 12) | (b >> 20);
    a += b;
    d ^= a;
    d = (d << 8) | (d >> 24);
    c += d;
    b ^= c;
    b = (b << 7) | (b >> 25);
}

template <class Word>
[[gnu::always_inline]] inline void block(const Word (&initial)[16], Word (&x)[16]) {
    __builtin_memcpy(x, initial, sizeof(x));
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
}
}
