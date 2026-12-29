// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "pcm.hpp"

namespace tunix::audio {
#if defined(__AVX2__)
namespace vector_pcm {
// All operations are on 8 adjacent samples. Load/store with memcpy so that
// a wrapped ring (or a packed stereo frame) needs no special alignment.
using Floats = float __attribute__((vector_size(32)));
using Words = unsigned __attribute__((vector_size(32)));
using Signed = int __attribute__((vector_size(32)));
using Shorts = int16_t __attribute__((vector_size(16)));

/// The filter banks are rounded to a full vector. The history is mirrored,
/// so even a window which straddles the ring uses contiguous, unaligned loads.
inline float dot(const float* samples, const float* bank, unsigned count) {
    Floats sums{};
    for (unsigned i = 0; i < count; i += 8) {
        Floats frame, weights;
        __builtin_memcpy(&frame, samples + i, sizeof(frame));
        __builtin_memcpy(&weights, bank + i, sizeof(weights));
        sums += frame * weights;
    }
    return ((sums[0] + sums[4]) + (sums[1] + sums[5])) +
           ((sums[2] + sums[6]) + (sums[3] + sums[7]));
}

inline Floats limit(Floats x) {
    return x > 1.f ? 1.f : x < -1.f ? -1.f : x;
}

inline Floats finite(Words bits) {
    // Clear infinities, NaNs and subnormals before any FP arithmetic.
    const auto exponent = bits & 0x7f800000u;
    const auto valid = (exponent - 0x00800000u) < 0x7f000000u;
    return __builtin_bit_cast(Floats, bits & valid);
}

inline Shorts quantize(Floats x) {
    // Match scale() exactly, including half-LSB ties on both sides of zero.
    // Adding 0.5f first would round the float *below* a tie up in some lanes.
    const auto scaled = limit(x) * 32768.f;
    auto integer = __builtin_convertvector(scaled, Signed);
    const auto fraction = scaled - __builtin_convertvector(integer, Floats);
    integer += (fraction <= -0.5f) - (fraction >= 0.5f);
    return __builtin_convertvector(integer > 32767 ? 32767 : integer, Shorts);
}

template <bool add, bool s16>
inline void convert(const uint8_t* __restrict in, uint8_t* __restrict out, size_t n, float gain) {
    while (n >= 8) {
        auto samples = finite(get<Words>(in));
        if constexpr (add) {
            put(out, get<Floats>(out) + limit(samples) * gain);
        } else if constexpr (s16) {
            put(out, quantize(samples * gain));
        } else {
            put(out, finite(__builtin_bit_cast(Words, limit(samples * gain))));
        }
        in += sizeof(Floats);
        out += s16 ? sizeof(Shorts) : sizeof(Floats);
        n -= 8;
    }
}
} // namespace vector_pcm
#endif
} // namespace tunix::audio
