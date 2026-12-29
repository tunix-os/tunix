// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/drivers/usb-audio/descriptor.hpp"
#include <cassert>
#include <cstdio>

void audio_usb() {
    // USB Audio 1.0 fixed frequency. The service cadence at 44.1kHz has
    // ten full-speed intervals per integral block, including a long packet.
    uint8_t bytes[]{9,  2,   0,  0,    1,  1,  0, 0x80, 50, 9, 4,    31,   0,    0, 1, 2,
                    0,  0,   9,  4,    31, 77, 1, 1,    2,  0, 0,    7,    0x24, 1, 1, 0,
                    1,  0,   11, 0x24, 2,  1,  2, 2,    16, 1, 0x44, 0xac, 0,    9, 5, 7,
                    13, 180, 0,  1,    0,  0,  7, 0x25, 1,  0, 0,    0,    0};
    bytes[2] = sizeof(bytes);
    tunix_usb_audio_device device{125, 0, sizeof(bytes), 0, 0, 1000, 254};
    auto unexpected = [](auto&) -> unsigned {
        assert(false);
        return 0;
    };
    uac::Descriptors fs{bytes, sizeof(bytes)};
    assert(fs.valid());
    auto choice = uac::select(device, fs, 31, unexpected);
    assert(choice.pipe.alternate == 77 && choice.pipe.packets == 10 && choice.config.period == 441);
    unsigned total = 0;
    for (unsigned i = 0; i < 10; ++i) {
        const unsigned n = choice.packet_size(i);
        assert(n == 176 || n == 180);
        total += n;
    }
    assert(total == 441 * 4 && !choice.pipe.frequency);
    bytes[49] = 179;
    assert(!uac::select(device, fs, 31, unexpected).score);
    bytes[49] = 180;
    bytes[48] = 5; // async output has no feedback
    assert(!uac::select(device, fs, 31, unexpected).score);
    for (size_t i = 0; i < sizeof(bytes); ++i)
        assert(!(uac::Descriptors{bytes, i}.valid()));

    // A UAC2 microphone streams 24-bit stereo from an independent clock.
    // Reject a missing, unreadable or mismatched source, however plausible
    // a default sample rate would look to an application.
    uint8_t mic[]{9,  2,    0,  0,    2, 1,  0, 0x80, 50, 8,    11,   8,  2,  1,    0,    32, 0,
                  9,  4,    8,  0,    0, 1,  1, 32,   0,  8,    0x24, 10, 44, 7,    7,    0,  0,
                  12, 0x24, 3,  7,    1, 1,  0, 3,    44, 0,    0,    0,  9,  4,    9,    0,  0,
                  1,  2,    32, 0,    9, 4,  9, 4,    1,  1,    2,    32, 0,  16,   0x24, 1,  7,
                  0,  1,    1,  0,    0, 0,  2, 3,    0,  0,    0,    0,  6,  0x24, 2,    1,  3,
                  24, 7,    5,  0x8c, 5, 42, 0, 1,    8,  0x25, 1,    0,  0,  0,    0,    0};
    mic[2] = sizeof(mic);
    uac::Descriptors hs{mic, sizeof(mic)};
    assert(hs.valid());
    device.bytes = sizeof(mic);
    device.intervals_per_second = 8000;
    auto read = [](auto& c) { return c.clock == 44 && c.control == 8 && c.id == 125 ? 48000 : 0; };
    auto input = uac::select(device, hs, 9, read);
    assert(input.config.direction == TU_AUDIO_CAPTURE && input.pipe.packets == 40 &&
           input.config.format.encoding == TU_AUDIO_S24 && input.config.period == 240);
    assert(!uac::select(device, hs, 9, [](auto&) { return 0; }).score);
    mic[42] = 0;
    assert(!uac::select(device, hs, 9, read).score);
    puts(
        "PASS: UAC1 fractional cadence, UAC2 microphone clock, packet capacity and descriptor bounds");
}
