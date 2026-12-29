// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/driver/audio_port.hpp>
#include <tunix/virtio_sound_layout.hpp>

namespace sound {
// OASIS VirtIO 1.3 section 5.14.6. All data on the x86 PCI transport is LE.
enum : uint32_t {
    jack_info = 1,
    pcm_info = 0x100,
    parameters,
    prepare,
    release,
    start,
    stop,
    map_info = 0x200,
    jack_connected = 0x1000,
    jack_disconnected,
    pcm_period = 0x1100,
    pcm_xrun,
    success = 0x8000,
    bad_message,
    unsupported
};

struct Query {
    uint32_t op, index, count, size;
};

struct Command {
    uint32_t op, stream;
};

struct Info {
    uint32_t node, features;
    uint64_t formats, rates;
    uint8_t input, minimum, maximum, padding[5];
};

struct Parameters {
    Command header;
    uint32_t buffer, period, features;
    uint8_t channels, encoding, rate, pad;
};

struct Completion {
    uint32_t status, latency;
};

static_assert(sizeof(Info) == 32 && sizeof(Parameters) == 24 && sizeof(Completion) == 8);

/// Derive a native hardware format. Stereo and 48 kHz are preferences only.
/// Keep software conversion in audio-srv. Never infer direction from stream ID.
inline bool negotiate(const Info& info, unsigned id, tunix_audio_config& config, Parameters& params,
                      uint32_t slots) {
    if (info.input > 1 || !info.minimum || info.minimum > info.maximum)
        return false;

    struct Encoding {
        unsigned code, encoding;
    };

    constexpr Encoding formats[]{{5, TU_AUDIO_S16},     {19, TU_AUDIO_F32}, {17, TU_AUDIO_S32},
                                 {15, TU_AUDIO_S24_32}, {11, TU_AUDIO_S24}, {4, TU_AUDIO_U8}};
    constexpr unsigned rates[]{5512,  8000,  11025, 16000, 22050,  32000,  44100,
                               48000, 64000, 88200, 96000, 176400, 192000, 384000};
    config.direction = info.input ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
    auto& f = config.format;
    f.channels = info.minimum > 2 ? info.minimum : info.maximum < 2 ? info.maximum : 2;
    f.channel_mask = f.channels == 2 ? 3 : 0;
    for (auto [code, encoding] : formats) {
        if (info.formats & (uint64_t(1) << code)) {
            params.encoding = code;
            f.encoding = encoding;
            break;
        }
    }
    unsigned distance = UINT32_MAX;
    for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); ++i) {
        const auto candidate = rates[i] < 48000 ? 48000 - rates[i] : rates[i] - 48000;
        if ((info.rates & (uint64_t(1) << i)) && candidate < distance) {
            params.rate = i;
            distance = candidate;
            f.rate = rates[i];
        }
    }
    const auto stride = tunix::audio::frame_bytes(f);
    if (!stride || stride > tunix::virtio::sound::payload_bytes)
        return false;
    const auto target = (f.rate + 199) / 200; // initial 5 ms quantum
    const auto available = tunix::virtio::sound::payload_bytes / stride;
    config.period = target < available ? target : available;
    // A transfer consists of two descriptors. Size the admission window
    // from the actual queue. The mixer separately tunes active fill.
    config.capacity = (slots < 2 ? 2 : slots) * config.period;
    params.header = {parameters, id};
    params.channels = f.channels;
    params.period = config.period * stride;
    params.buffer = config.capacity * stride;
    return true;
}
} // namespace sound
