// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pcm_vector.hpp"
#include <math.h>
#include <stdlib.h>

namespace tunix::audio {
namespace {
// WAVEFORMATEXTENSIBLE order. A zero mask has no implicit surround layout.
enum Speaker : uint32_t {
    left = 1,
    right = 2,
    center = 4,
    lfe = 8,
    rear_left = 16,
    rear_right = 32,
    rear_center = 256,
    side_left = 512,
    side_right = 1024
};

uint32_t speakers(tunix_audio_format f) {
    if (f.channel_mask)
        return f.channel_mask;
    return f.channels == 1 ? center : f.channels == 2 ? left | right : 0;
}

// Only fold a channel if its own speaker is missing. Do not send bass
// effects to full range speakers or synthesize a subwoofer feed.
float coefficient(uint32_t in, uint32_t out, uint32_t inputs, uint32_t outputs) {
    if (in & outputs)
        return in == out ? 1.0f : 0.0f;
    constexpr float equal_power = 0.7071067812f;
    if (outputs == center) {
        if (in == left || in == right || in == rear_center)
            return 0.5f;
        return in == lfe ? 0.0f : 0.5f * equal_power;
    }
    if (out != left && out != right)
        return 0;
    if (in == center)
        return inputs == center ? 1.0f : equal_power;
    if (in == rear_center)
        return 0.5f;
    if (in & (out == left ? rear_left | side_left : rear_right | side_right))
        return equal_power;
    return 0;
}

bool same_order(tunix_audio_format a, tunix_audio_format b) {
    return a.channels == b.channels &&
           (!a.channel_mask || !b.channel_mask || a.channel_mask == b.channel_mask);
}

// 32 taps at unity. Downsampling widens the kernel in input samples.
// Round to whole vectors, keeping the latency and the memory charge exact.
unsigned taps(uint32_t input, uint32_t output) {
    if (input <= output)
        return 32;
    return 8 * ((uint64_t(input) * 4 + output - 1) / output);
}

void store(uint8_t* out, uint32_t encoding, float sample, bool add) {
    if (add)
        put(out, get<float>(out) + sample);
    else
        encode(out, encoding, sample);
}

void skip(Span& span, tunix_audio_format format, uint32_t count) {
    span.data += size_t(frame_bytes(format)) * count;
    span.count -= count;
}
}

Converter::~Converter() {
    free(samples_);
    free(table_);
    free(matrix_);
}

int Converter::route() {
    if (same_order(from_, to_))
        return 0;
    const auto inputs = speakers(from_), outputs = speakers(to_);
    constexpr unsigned known =
        left | right | center | lfe | rear_left | rear_right | rear_center | side_left | side_right;
    if (!inputs || !outputs || ((inputs | outputs) & ~known))
        return ENOTSUP;
    // A labelled format has at most as many channels as its speaker bits.
    matrix_ = static_cast<float*>(calloc(size_t(from_.channels) * to_.channels, sizeof(float)));
    if (!matrix_)
        return ENOMEM;
    auto* weight = matrix_;
    uint32_t mapped = 0;
    for (auto o = outputs; o; o &= o - 1) {
        for (auto i = inputs; i; i &= i - 1) {
            const auto speaker = i & -i;
            *weight = coefficient(speaker, o & -o, inputs, outputs);
            if (*weight++)
                mapped |= speaker;
        }
    }
    return mapped && !(inputs & ~mapped & ~lfe) ? 0 : ENOTSUP;
}

float Converter::channel(const uint8_t* frame, uint32_t index, bool add) const {
    const auto sample = [&](uint32_t source) {
        const auto* p = frame + size_t(sample_bytes(from_.encoding)) * source;
        // Limit each contributor on its way INTO the bus. Keep the sum's
        // headroom until the master gain is applied on its way out.
        return !add && from_.encoding == TU_AUDIO_F32 ? clean(get<float>(p))
                                                      : decode(p, from_.encoding);
    };
    if (!matrix_)
        return sample(index);
    const auto* row = matrix_ + size_t(index) * from_.channels;
    float result = 0;
    for (unsigned i = 0; i < from_.channels; ++i)
        if (row[i])
            result += sample(i) * row[i];
    return result;
}

int Converter::cost(tunix_audio_format input, tunix_audio_format output, bool async,
                    size_t& bytes) {
    bytes = 0;
    if (!frame_bytes(input) || !frame_bytes(output) ||
        (input.encoding != TU_AUDIO_F32 && output.encoding != TU_AUDIO_F32))
        return EINVAL;
    // The supported conversion range matches libsamplerate. Keep bogus rates
    // from consuming unbounded setup time on a high-memory machine, even if
    // a large enough filter bank could fit. This is a converter property,
    // independent of endpoint count and of the device's native sample rate.
    constexpr uint64_t max_factor = 256;
    if (input.rate > max_factor * output.rate || output.rate > max_factor * input.rate)
        return ENOTSUP;
    if (!same_order(input, output)) {
        if (!speakers(input) || !speakers(output))
            return ENOTSUP;
        bytes = size_t(input.channels) * output.channels * sizeof(float);
    }
    if (async || input.rate != output.rate)
        bytes += (phases + 2ull * output.channels) * taps(input.rate, output.rate) * sizeof(float);
    return 0;
}

int Converter::prepare(tunix_audio_format input, tunix_audio_format output, bool async) {
    if (from_.rate)
        return EINVAL;
    size_t bytes;
    if (const int e = cost(input, output, async, bytes))
        return e;
    from_ = input;
    to_ = output;
    if (const auto error = route())
        return error;
    tick_ = uint64_t(output.rate) * 1000000;
    if (!async && input.rate == output.rate)
        return 0;

    // Windowed sinc, normalized independently for each fractional phase.
    // Widen the kernel when downsampling to keep the transition band narrow.
    const double ratio = double(input.rate) / output.rate;
    const double stretch = ratio > 1 ? ratio : 1;
    taps_ = taps(input.rate, output.rate);
    const double cutoff = 0.92 / stretch;
    const size_t history = size_t(output.channels) * 2 * taps_;
    samples_ = static_cast<float*>(calloc(history, sizeof(float)));
    table_ = static_cast<float*>(calloc(size_t(phases) * taps_, sizeof(float)));
    if (!samples_ || !table_)
        return ENOMEM;
    for (unsigned p = 0; p < phases; ++p) {
        float* bank = table_ + size_t(p) * taps_;
        double total = 0;
        for (unsigned i = 0; i < taps_; ++i) {
            const double x = double(i) - (taps_ / 2 - 1) - double(p) / phases;
            const double a = M_PI * x;
            const double sinc = x == 0 ? cutoff : sin(cutoff * a) / a;
            const double window = 0.42 + 0.5 * cos(2 * a / taps_) + 0.08 * cos(4 * a / taps_);
            bank[i] = float(window * sinc);
            total += bank[i];
        }
        for (unsigned i = 0; i < taps_; ++i)
            bank[i] = float(bank[i] / total);
    }
    reset();
    return 0;
}

void Converter::reset() {
    head_ = 0;
    phase_ = 0;
    tail_ = 0;
    trim(0);
    if (samples_)
        memset(samples_, 0, size_t(taps_) * 2 * to_.channels * sizeof(float));
}

void Converter::push(const uint8_t* frame, bool add) {
    if (!head_)
        head_ = taps_;
    --head_;
    for (unsigned c = 0; c < to_.channels; ++c) {
        auto* sample = samples_ + size_t(c) * 2 * taps_ + head_;
        sample[0] = sample[taps_] = frame ? channel(frame, c, add) : 0;
    }
}

void Converter::output(uint8_t* frame, float gain, bool add) {
    // phase_ is the distance back from the newest input, in output-rate ticks.
    const auto p = phase_ * phases / tick_;
    const auto* bank = table_ + (p < phases ? p : phases - 1) * taps_;
    for (unsigned c = 0; c < to_.channels; ++c) {
        const auto* s = samples_ + size_t(c) * 2 * taps_ + head_;
#if defined(__AVX2__)
        const float sum = vector_pcm::dot(s, bank, taps_);
#else
        float sum = 0;
        for (unsigned t = 0; t < taps_; ++t)
            sum += s[t] * bank[t];
#endif
        store(frame, to_.encoding, sum * gain, add);
        frame += sample_bytes(to_.encoding);
    }
}

void Converter::direct(const uint8_t* __restrict in, uint8_t* __restrict out, uint32_t frames,
                       float gain, bool add) {
    // Keep common equal-rate loops contiguous. No raw pointer alignment
    // assumption, even when a producer splits at an odd frame boundary.
    if (!matrix_) {
        size_t n = size_t(frames) * to_.channels;
        if (add && from_.encoding == TU_AUDIO_S16) {
            const auto scale = gain / 32768;
            for (size_t i = 0; i < n; ++i)
                put(out + 4 * i, get<float>(out + 4 * i) + get<int16_t>(in + 2 * i) * scale);
            return;
        }
        if (from_.encoding == TU_AUDIO_F32 &&
            (to_.encoding == TU_AUDIO_S16 || to_.encoding == TU_AUDIO_F32)) {
#if defined(__AVX2__)
            if (add)
                vector_pcm::convert<true, false>(in, out, n, gain);
            else if (to_.encoding == TU_AUDIO_S16)
                vector_pcm::convert<false, true>(in, out, n, gain);
            else
                vector_pcm::convert<false, false>(in, out, n, gain);
            const auto bulk = n & ~size_t(7);
            in += bulk * sizeof(float);
            out += bulk * sample_bytes(to_.encoding);
            n -= bulk;
#endif
            for (; n; --n) {
                const auto x = clean(get<float>(in));
                store(out, to_.encoding, (add ? clamp(x) : x) * gain, add);
                out += sample_bytes(to_.encoding);
                in += sizeof(float);
            }
            return;
        }
    }
    while (frames--) {
        for (unsigned c = 0; c < to_.channels; ++c) {
            const float value = channel(in, c, add) * gain;
            store(out, to_.encoding, value, add);
            out += sample_bytes(to_.encoding);
        }
        in += frame_bytes(from_);
    }
}

void Converter::run(Span& input, Span& dest, float gain, bool add) {
    if (!taps_) {
        const auto count = input.count < dest.count ? input.count : dest.count;
        if (count) {
            direct(input.data, dest.data, count, gain, add);
            skip(input, from_, count);
            skip(dest, to_, count);
        }
        return;
    }
    while (dest.count) {
        if (phase_ < step_) {
            if (!input.count)
                return;
            push(input.data, add);
            tail_ = taps_;
            skip(input, from_, 1);
            phase_ += tick_;
        } else {
            phase_ -= step_;
            output(dest.data, gain, add);
            skip(dest, to_, 1);
        }
    }
}

bool Converter::finish(Span& dest, float gain) {
    if (!taps_)
        return true;
    while (dest.count && (tail_ || phase_ >= step_)) {
        if (phase_ < step_) {
            push(nullptr, true);
            --tail_;
            phase_ += tick_;
        } else {
            phase_ -= step_;
            output(dest.data, gain, true);
            skip(dest, to_, 1);
        }
    }
    return !tail_ && phase_ < step_;
}
} // namespace tunix::audio
