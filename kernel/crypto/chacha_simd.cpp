// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fortuna.hpp>
#include "chacha_core.hpp"

namespace kernel::crypto {
namespace {
// Consume complete batches only. A partial batch could generate blocks that
// belong to the rekey or to the next reservation. The caller owns xstate.
template <class Word>
[[gnu::always_inline]] inline void batches(const uint8_t* key, Counter& counter, uint8_t*& out,
                                           size_t& bytes) {
    constexpr size_t lanes = sizeof(Word) / sizeof(uint32_t);
    Word initial[16], x[16];
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned lane = 0; lane < lanes; ++lane)
            initial[i][lane] = chacha::constants[i];
    for (unsigned i = 0; i < 8; ++i) {
        uint32_t word;
        __builtin_memcpy(&word, key + 4 * i, sizeof(word));
        for (unsigned lane = 0; lane < lanes; ++lane)
            initial[i + 4][lane] = word;
    }

    while (bytes >= sizeof(x)) {
        for (unsigned lane = 0; lane < lanes; ++lane) {
            initial[12][lane] = uint32_t(counter.low);
            initial[13][lane] = uint32_t(counter.low >> 32);
            initial[14][lane] = uint32_t(counter.high);
            initial[15][lane] = uint32_t(counter.high >> 32);
            counter.add(1);
        }
        chacha::block(initial, x);

        // Transpose from word-major lanes into consecutive little-endian
        // blocks. The destination need not be aligned for a word store.
        for (unsigned lane = 0; lane < lanes; ++lane)
            for (unsigned i = 0; i < 16; ++i) {
                const uint32_t word = x[i][lane];
                __builtin_memcpy(out, &word, sizeof(word));
                out += sizeof(word);
            }
        bytes -= sizeof(x);
    }
    wipe(initial, sizeof(initial));
    wipe(x, sizeof(x));
}
}

[[gnu::target("avx2")]] void chacha_avx2(const uint8_t key[32], Counter counter, uint8_t* out,
                                         size_t bytes) {
    using Word = uint32_t __attribute__((vector_size(32)));
    static_assert(16 * sizeof(Word) == avx2_batch);
    if (bytes >= avx2_batch)
        batches<Word>(key, counter, out, bytes);
    if (bytes)
        chacha_scalar(key, counter, out, bytes);
}

[[gnu::target("avx512f,avx2")]] void chacha_avx512(const uint8_t key[32], Counter counter,
                                                   uint8_t* out, size_t bytes) {
    using Word = uint32_t __attribute__((vector_size(64)));
    static_assert(16 * sizeof(Word) == avx512_batch);
    if (bytes >= avx512_batch)
        batches<Word>(key, counter, out, bytes);
    if (bytes)
        chacha_avx2(key, counter, out, bytes);
}
}
