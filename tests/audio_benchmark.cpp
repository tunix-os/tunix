// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Measure active PCM work separately from process creation, IPC and device
// scheduling. A loop consumes and produces exactly five milliseconds of PCM.
#include "pcm.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace tunix::audio;
using Clock = std::chrono::steady_clock;

static void measure(tunix_audio_format in, tunix_audio_format out, bool add) {
    constexpr unsigned hz = 200;
    constexpr unsigned periods = 1000;
    Converter converter;
    if (converter.prepare(in, out))
        std::abort();
    std::vector<uint8_t> source(frame_bytes(in) * ((in.rate + hz - 1) / hz));
    std::vector<uint8_t> sink(frame_bytes(out) * out.rate / hz);
    for (size_t i = 0; i < source.size() / sample_bytes(in.encoding); ++i)
        encode(source.data() + i * sample_bytes(in.encoding), in.encoding,
               (int(i % 101) - 50) * 0.000001f);
    std::array<double, 7> ns;
    for (auto& sample : ns) {
        const auto start = Clock::now();
        for (unsigned p = 0; p < periods; ++p) {
            // 44.1 kHz needs 220.5 samples per period. Carry the fraction.
            const auto frames = ((p + 1) * in.rate + hz - 1) / hz - (p * in.rate + hz - 1) / hz;
            Span input{source.data(), frames}, output{sink.data(), out.rate / hz};
            converter.run(input, output, 0.98f, add);
            if (input.count || output.count)
                std::abort();
            asm volatile("" : : "r"(sink.data()) : "memory");
        }
        sample = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / periods;
    }
    std::sort(ns.begin(), ns.end());
    std::printf("audio %-6s %u Hz %uch %s -> %u Hz %uch %s median %.0f ns/period\n",
                add ? "mix" : "output", in.rate, in.channels,
                in.encoding == TU_AUDIO_F32 ? "f32" : "s16", out.rate, out.channels,
                out.encoding == TU_AUDIO_F32 ? "f32" : "s16", ns[ns.size() / 2]);
}

int main() {
    const tunix_audio_format bus{48000, 2, TU_AUDIO_F32, 3}, s16{48000, 2, TU_AUDIO_S16, 3};
    measure(bus, s16, false);
    measure(bus, bus, false);
    measure(s16, bus, true);
    for (auto rate : {44100u, 48000u, 96000u, 192000u})
        measure({rate, 2, TU_AUDIO_F32, 3}, bus, true);
    measure({48000, 6, TU_AUDIO_F32, 0x60f}, bus, true);
}
