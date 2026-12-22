// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fortuna.hpp>

// Independent ChaCha blocks occupy SIMD lanes; the stream is byte-identical to
// the scalar FreeBSD-compatible 128-bit-counter construction.
namespace kernel::crypto {
__attribute__((target("avx2"))) void chacha_avx2(const uint8_t key[32], Counter counter,
                                                 uint8_t* out, size_t bytes) {
    using V = uint32_t __attribute__((vector_size(32)));
    V initial[16]{}, x[16];
    const uint32_t constants[]{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (unsigned lane = 0; lane < 8; ++lane) {
        for (unsigned i = 0; i < 4; ++i)
            initial[i][lane] = constants[i];
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned j = 0; j < 4; ++j)
                initial[4 + i][lane] |= uint32_t(key[4 * i + j]) << (8 * j);
    }
    while (bytes >= 512) {
        for (unsigned lane = 0; lane < 8; ++lane) {
            auto c = counter;
            c.add(lane);
            initial[12][lane] = uint32_t(c.low);
            initial[13][lane] = uint32_t(c.low >> 32);
            initial[14][lane] = uint32_t(c.high);
            initial[15][lane] = uint32_t(c.high >> 32);
        }
        for (unsigned i = 0; i < 16; ++i)
            x[i] = initial[i];
#define ROT(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define Q(a, b, c, d)                                                                              \
    a += b;                                                                                        \
    d = ROT(d ^ a, 16);                                                                            \
    c += d;                                                                                        \
    b = ROT(b ^ c, 12);                                                                            \
    a += b;                                                                                        \
    d = ROT(d ^ a, 8);                                                                             \
    c += d;                                                                                        \
    b = ROT(b ^ c, 7)
        for (unsigned round = 0; round < 10; ++round) {
            Q(x[0], x[4], x[8], x[12]);
            Q(x[1], x[5], x[9], x[13]);
            Q(x[2], x[6], x[10], x[14]);
            Q(x[3], x[7], x[11], x[15]);
            Q(x[0], x[5], x[10], x[15]);
            Q(x[1], x[6], x[11], x[12]);
            Q(x[2], x[7], x[8], x[13]);
            Q(x[3], x[4], x[9], x[14]);
        }
#undef Q
#undef ROT
        for (unsigned i = 0; i < 16; ++i)
            x[i] += initial[i];
        for (unsigned lane = 0; lane < 8; ++lane)
            for (unsigned i = 0; i < 64; ++i)
                out[lane * 64 + i] = uint8_t(x[i / 4][lane] >> ((i % 4) * 8));

        counter.add(8);
        out += 512;
        bytes -= 512;
    }
    wipe(initial, sizeof(initial));
    wipe(x, sizeof(x));
    if (bytes)
        chacha_scalar(key, counter, out, bytes);
}

__attribute__((target("avx512f"))) void chacha_avx512(const uint8_t key[32], Counter counter,
                                                      uint8_t* out, size_t bytes) {
    using V = uint32_t __attribute__((vector_size(64)));
    V initial[16]{}, x[16];
    const uint32_t constants[]{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (unsigned lane = 0; lane < 16; ++lane) {
        for (unsigned i = 0; i < 4; ++i)
            initial[i][lane] = constants[i];
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned j = 0; j < 4; ++j)
                initial[4 + i][lane] |= uint32_t(key[4 * i + j]) << (8 * j);
    }
    while (bytes >= 1024) {
        for (unsigned lane = 0; lane < 16; ++lane) {
            auto c = counter;
            c.add(lane);
            initial[12][lane] = uint32_t(c.low);
            initial[13][lane] = uint32_t(c.low >> 32);
            initial[14][lane] = uint32_t(c.high);
            initial[15][lane] = uint32_t(c.high >> 32);
        }
        for (unsigned i = 0; i < 16; ++i)
            x[i] = initial[i];
#define ROT(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define Q(a, b, c, d)                                                                              \
    a += b;                                                                                        \
    d = ROT(d ^ a, 16);                                                                            \
    c += d;                                                                                        \
    b = ROT(b ^ c, 12);                                                                            \
    a += b;                                                                                        \
    d = ROT(d ^ a, 8);                                                                             \
    c += d;                                                                                        \
    b = ROT(b ^ c, 7)
        for (unsigned round = 0; round < 10; ++round) {
            Q(x[0], x[4], x[8], x[12]);
            Q(x[1], x[5], x[9], x[13]);
            Q(x[2], x[6], x[10], x[14]);
            Q(x[3], x[7], x[11], x[15]);
            Q(x[0], x[5], x[10], x[15]);
            Q(x[1], x[6], x[11], x[12]);
            Q(x[2], x[7], x[8], x[13]);
            Q(x[3], x[4], x[9], x[14]);
        }
#undef Q
#undef ROT
        for (unsigned i = 0; i < 16; ++i)
            x[i] += initial[i];
        for (unsigned lane = 0; lane < 16; ++lane)
            for (unsigned i = 0; i < 64; ++i)
                out[lane * 64 + i] = uint8_t(x[i / 4][lane] >> ((i % 4) * 8));

        counter.add(16);
        out += 1024;
        bytes -= 1024;
    }
    wipe(initial, sizeof(initial));
    wipe(x, sizeof(x));
    if (bytes)
        chacha_scalar(key, counter, out, bytes);
}
}
