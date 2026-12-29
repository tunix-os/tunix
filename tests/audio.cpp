// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pcm.hpp"
#include "timing.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>
#include <thread>

using namespace tunix::audio;

namespace {
void formats() {
    for (uint32_t fmt = TU_AUDIO_U8; fmt <= TU_AUDIO_S24_32; ++fmt) {
        uint8_t sample[10]{};
        for (int i = -120; i <= 120; ++i) {
            const auto value = float(i) / 100;
            sample[0] = sample[sample_bytes(fmt) + 1] = 0xa5;
            encode(sample + 1, fmt, value);
            assert(sample[0] == 0xa5 && sample[sample_bytes(fmt) + 1] == 0xa5);
            const auto error = std::abs(decode(sample + 1, fmt) - clamp(value));
            assert(error <= (fmt == TU_AUDIO_U8 ? 1.0f / 128 : 1.0f / 32768));
        }
    }
    const tunix_audio_format bus{48000, 2, TU_AUDIO_F32, 3};
    size_t dsp{};
    assert(!Converter::cost(bus, bus, false, dsp) && !dsp);
    assert(!Converter::cost(bus, bus, true, dsp) && dsp);
    for (const unsigned rate : {1u, UINT32_MAX}) {
        auto other = bus;
        other.rate = rate;
        assert(Converter::cost(other, bus, false, dsp) == ENOTSUP);
        assert(Converter::cost(bus, other, false, dsp) == ENOTSUP);
    }
    float invalid[] = {NAN, INFINITY, -INFINITY};
    for (float x : invalid)
        assert(!decode(reinterpret_cast<uint8_t*>(&x), TU_AUDIO_F32));
    assert(!frame_bytes({0, 2, TU_AUDIO_S16, 0}));
    assert(!frame_bytes({48000, UINT32_MAX, TU_AUDIO_F32, 0}));
    assert(!frame_bytes({48000, 2, TU_AUDIO_F32, 1}));
    assert(!storage(0, 2) && !storage(9, 0));
    assert(storage(1025, 4) == 3 * page);
}

void mix() {
    // Each vector size and a scalar tail. Preserve accumulated headroom,
    // saturate at the device, and agree on the exact half-sample boundary.
    const float tie = 0.5f / 32768;
    float samples[] = {
        -INFINITY, NAN, INFINITY,    1.75f, -1.25f, tie,   -tie, std::nextafter(tie, 0.0f),
        -1,        1,   __FLT_MIN__, 0,     0.3f,   -0.71f};
    for (auto gain : {0.0f, 0.25f, 1.0f}) {
        for (auto fmt : {TU_AUDIO_F32, TU_AUDIO_S16}) {
            const tunix_audio_format f{48000, 1, TU_AUDIO_F32, 0}, to{48000, 1, fmt, 0};
            Converter c;
            assert(!c.prepare(f, to));
            for (unsigned length = 1; length < 80; ++length) {
                uint8_t in[324]{}, out[324]{}, expected[324]{};
                for (unsigned i = 0; i < length; ++i) {
                    auto x = samples[(i + length) % (sizeof(samples) / sizeof(float))];
                    put(in + 1 + 4 * i, x);
                    encode(expected + 3 + sample_bytes(fmt) * i, fmt, clean(x) * gain);
                }
                Span a{in + 1, length}, b{out + 3, length};
                c.run(a, b, gain, false);
                assert(!a.count && !b.count && !memcmp(out, expected, sizeof(out)));
            }
        }
    }
    // Fold the two side channels and center into the front pair. Do not
    // insert LFE, and reject ambiguous unlabelled multichannel remapping.
    tunix_audio_format stereo{48000, 2, TU_AUDIO_F32, 3}, surround{48000, 6, TU_AUDIO_F32, 0x60f};
    Converter down, up, unknown;
    assert(!down.prepare(surround, stereo) && !up.prepare(stereo, surround));
    float input[]{1, 0, 0.5f, 1, 0, 0.5f}, reduced[2]{}, expanded[6]{};
    Span a{reinterpret_cast<uint8_t*>(input), 1}, b{reinterpret_cast<uint8_t*>(reduced), 1};
    down.run(a, b, 1, true);
    assert(std::abs(reduced[0] - 1.353553f) < 1e-5 && std::abs(reduced[1] - 0.707107f) < 1e-5);
    a = {reinterpret_cast<uint8_t*>(reduced), 1};
    b = {reinterpret_cast<uint8_t*>(expanded), 1};
    up.run(a, b, 0.5f, false);
    assert(expanded[0] == reduced[0] * 0.5f && expanded[1] == reduced[1] * 0.5f);
    for (unsigned i = 2; i < 6; ++i)
        assert(expanded[i] == 0);
    surround.channel_mask = 0;
    assert(unknown.prepare(surround, stereo) == ENOTSUP);
}

void ring() {
    constexpr unsigned cap = 131;
    alignas(64) uint8_t bytes[storage(cap, 4)]{};
    Cursor reader{};
    Queue w, r;
    w.bind(bytes, &reader, true, cap, 4);
    r.bind(bytes, &reader, false, cap, 4);
    r.own->position = UINT64_MAX;
    assert(w.scan() == EPROTO);
    r.own->position = 0;
    assert(!r.scan() && !r.available());
    assert(r.advance(1) == EINVAL && w.advance(cap + 1) == EINVAL);
    constexpr unsigned n = 4000003;
    auto worker = [](Queue& q) {
        unsigned index = 0;
        while (index < n) {
            assert(!q.scan());
            auto span = q.span();
            if (!span.count) {
                std::this_thread::yield();
                continue;
            }
            if (span.count > n - index)
                span.count = n - index;
            for (unsigned j = 0; j < span.count; ++j) {
                if (q.writing())
                    put(span.data + j * 4, index);
                else
                    assert(get<unsigned>(span.data + j * 4) == index);
                ++index;
            }
            assert(!q.advance(span.count));
        }
    };
    std::thread producer(worker, std::ref(w));
    worker(r);
    producer.join();
    assert(!w.scan() && w.available() == cap);
    w.own->position = 0;
    assert(r.scan() == EPROTO);
    w.own->position = n + cap + 1;
    assert(r.scan() == EPROTO);
    r.own->position = n + 1;
    assert(w.scan() == EPROTO);
    w.report(51, 101, 1, 2, 4);
    tunix_audio_status status{};
    assert(r.observe(status) && status.position == 51 && status.delay == 4);
    w.own->stamp |= 1;
    assert(!r.observe(status));
}

std::vector<float> convert(uint32_t in, uint32_t out, uint32_t chunk, uint32_t frequency) {
    Converter c;
    assert(!c.prepare({in, 1, TU_AUDIO_F32, 0}, {out, 2, TU_AUDIO_F32, 3}));
    std::vector<float> src(in), dst(out * 2);
    for (unsigned i = 0; i < in; ++i)
        src[i] = float(std::cos(double(i) * frequency * 2 * M_PI / in));
    uint32_t read = 0, written = 0;
    while (written < out) {
        auto take = std::min(in - read, chunk);
        auto space = std::min(out - written, chunk);
        Span a{reinterpret_cast<uint8_t*>(src.data() + read), take};
        Span b{reinterpret_cast<uint8_t*>(dst.data() + 2 * written), space};
        c.run(a, b, 0.75f, true);
        assert(a.count < take || b.count < space);
        read += take - a.count;
        written += space - b.count;
    }
    assert(read == in);
    for (uint32_t i = 0; i < out; ++i)
        assert(dst[2 * i] == dst[2 * i + 1]);
    return dst;
}
}

void timing() {
    Lead lead;
    assert(lead.reset(32768, 128) == 384);
    assert(lead.observe(128, 0, 256, 1) == 384);
    assert(lead.observe(256, 0, 0, 2000001) == 384);
    assert(lead.observe(384, 0, 0, 4000001) == 512);
    assert(lead.observe(1000, 0, 256, 6000000001ull) == 384);
    assert(lead.observe(1001, 1, 128, 7000000001ull) == 512);
    // Model independent +/-350 ppm clocks. Feed the actual converter the
    // estimated occupancy before each 5ms quantum, including fractional frames.
    for (int ppm : {-350, 350}) {
        ClockServo clock;
        Converter c;
        const tunix_audio_format format{48000, 1, TU_AUDIO_F32, 0};
        assert(!c.prepare(format, format, true));
        float source[250]{}, dest[240]{};
        double queued = 960;
        int32_t adjustment = 0;
        for (unsigned tick = 0; tick < 6000; ++tick) {
            adjustment = clock.update(uint32_t(queued), 1920, 240, 48000);
            c.trim(adjustment);
            Span a{reinterpret_cast<uint8_t*>(source), 250};
            Span b{reinterpret_cast<uint8_t*>(dest), 240};
            c.run(a, b, 1, false);
            assert(!b.count);
            queued += 240.0 * (1.0 + ppm * 1e-6) - (250 - a.count);
            assert(queued > 640 && queued < 1280);
        }
        std::printf("audio: %+d ppm source, %+d ppm trim, %.1f queued frames at 30s\n", ppm,
                    adjustment, queued);
        assert(abs(ppm - adjustment) < 10);
        c.reset();
        source[0] = 1;
        Span impulse{reinterpret_cast<uint8_t*>(source), 1};
        Span b{reinterpret_cast<uint8_t*>(dest), 240};
        c.run(impulse, b, 1, true);
        assert(c.finish(b, 1) && std::abs(dest[15]) > 0.9);
    }
}

void audio_usb();
void audio_hda();

int main() {
    audio_usb();
    audio_hda();
    timing();
    formats();
    mix();
    ring();
    for (auto input : {8000, 44100, 48000, 96000, 192000}) {
        const auto a = convert(input, 48000, UINT32_MAX, 1000);
        for (auto count : {1, 7, 511})
            assert(a == convert(input, 48000, count, 1000));
        double e = 0;
        for (size_t i = 960; i < a.size(); ++i)
            e += a[i] * a[i];
        assert(std::abs(e / (a.size() - 960) - 0.75 * 0.75 / 2) < 0.001);
    }
    const auto alias = convert(96000, 48000, 49, 36000);
    for (size_t i = 256; i < alias.size(); ++i)
        assert(std::abs(alias[i]) < 0.001);
    std::puts(
        "audio: ring wrap, publication, malformed cursors, PCM formats, resampling and alias rejection passed");
}
