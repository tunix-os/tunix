// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/driver/audio_queue.hpp>
#include <string.h>

namespace tunix::audio {
/** Conversion at the edges of a graph. Interleaved float inside. Saturate at
 * final output, never let NaN, infinity or denormals poison other streams.
 */
inline float clean(float x) {
    return __builtin_isfinite(x) && __builtin_fabsf(x) >= __FLT_MIN__ ? x : 0.0f;
}

inline float clamp(float x) {
    return x >= 1 ? 1 : x <= -1 ? -1 : clean(x);
}

template <class T> inline T get(const uint8_t* p) {
    T value;
    __builtin_memcpy(&value, p, sizeof(value));
    return value;
}

template <class T> inline void put(uint8_t* p, T value) {
    __builtin_memcpy(p, &value, sizeof(value));
}

inline float decode(const uint8_t* p, uint32_t encoding) {
    switch (encoding) {
    case TU_AUDIO_U8:
        return (int(*p) - 128) * (1.0f / 128);
    case TU_AUDIO_S16:
        return get<int16_t>(p) * (1.0f / 32768);
    case TU_AUDIO_S24:
    case TU_AUDIO_S24_32: {
        const uint32_t word = p[0] | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16);
        return int32_t(word << 8) * (1.0f / 2147483648.0f);
    }
    case TU_AUDIO_S32:
        return get<int32_t>(p) * (1.0f / 2147483648.0f);
    case TU_AUDIO_F32:
        return clamp(clean(get<float>(p)));
    case TU_AUDIO_F64:
        return clamp(clean(float(get<double>(p))));
    default:
        return 0;
    }
}

inline int32_t scale(float x, double full) {
    const double sample = x * full;
    return int32_t(sample >= full - 1 ? full - 1
                   : sample <= -full  ? -full
                   : sample >= 0      ? sample + 0.5
                                      : sample - 0.5);
}

inline void encode(uint8_t* p, uint32_t encoding, float value) {
    const auto x = clamp(value);
    switch (encoding) {
    case TU_AUDIO_U8:
        *p = uint8_t(scale(x, 128) + 128);
        break;
    case TU_AUDIO_S16:
        put(p, int16_t(scale(x, 32768)));
        break;
    case TU_AUDIO_S24: {
        const auto word = uint32_t(scale(x, 8388608));
        p[0] = uint8_t(word);
        p[1] = uint8_t(word >> 8);
        p[2] = uint8_t(word >> 16);
        break;
    }
    case TU_AUDIO_S24_32:
        put(p, scale(x, 8388608));
        break;
    case TU_AUDIO_S32:
        put(p, scale(x, 2147483648.0));
        break;
    case TU_AUDIO_F32:
        put(p, x);
        break;
    case TU_AUDIO_F64:
        put(p, double(x));
        break;
    }
}

/** Control-thread prepared polyphase low-pass converter. Phase and history
 * carry across arbitrary graph periods and ring wrap. Equal rates bypass FIR.
 * The callback thread allocates nothing and never looks up an external table.
 */
class Converter {
    static constexpr unsigned phases = 256;
    tunix_audio_format from_{}, to_{};
    uint32_t taps_{}, head_{};
    uint64_t phase_{}, step_{}, tick_{};
    uint32_t tail_{};
    float *samples_{}, *table_{};
    float* matrix_{}; ///< Output-major speaker coefficients. Null for identical order.

    int route();
    float channel(const uint8_t* frame, uint32_t index, bool add) const;
    void push(const uint8_t* frame, bool add);
    void output(uint8_t* frame, float gain, bool add);
    void direct(const uint8_t* in, uint8_t* out, uint32_t frames, float gain, bool add);

public:
    Converter() = default;
    Converter(const Converter&) = delete;
    Converter& operator=(const Converter&) = delete;
    ~Converter();
    /// Check conversion geometry and return the committed DSP bytes before
    /// any allocations. The same calculation is used by prepare().
    static int cost(tunix_audio_format input, tunix_audio_format output, bool async, size_t& bytes);
    /// Setup on a fresh converter. One side must be the native float mix.
    int prepare(tunix_audio_format input, tunix_audio_format output, bool async = false);

    /// Trim for an asynchronous source. Call between quanta, never mid-frame.
    void trim(int32_t ppm) {
        step_ = uint64_t(from_.rate) * (1000000 + ppm);
    }

    /// Emit delayed filter samples. Returns true once all tail samples are retired.
    bool finish(Span& dest, float gain);
    /// Discard interpolation history on discontinuity.
    void reset();

    /// Number of delayed frames at the source rate.
    uint32_t latency() const {
        return taps_ / 2;
    }

    /// Advance both spans. Adding is valid only for float output.
    void run(Span& input, Span& output, float gain, bool add);
};

} // namespace tunix::audio
