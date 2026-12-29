// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * USB Audio 1.0 and 2.0 Type I PCM selection. See USB Audio Device Class
 * §4, Audio Data Formats §2.3, and Linux sound/usb/{stream,format,clock}.c.
 * The driver selects one supported alternate per streaming interface.
 * Other functions on a composite device retain their own interfaces.
 */
#pragma once

#include <tunix/audio.h>
#include <tunix/usb_audio.h>
#include <stdint.h>
#include <stddef.h>

namespace uac {
inline unsigned le16(const uint8_t* b) {
    return b[0] | (unsigned(b[1]) << 8);
}

inline unsigned le24(const uint8_t* b) {
    return le16(b) | (unsigned(b[2]) << 16);
}

struct Descriptors {
    const uint8_t* p;
    size_t left;

    const uint8_t* next() {
        if (left < 2 || *p < 2 || *p > left)
            return nullptr;
        auto* b = p;
        p += b[0];
        left -= b[0];
        return b;
    }

    /// Malformed descriptors anywhere invalidate the configuration.
    bool valid() const {
        Descriptors d = *this;
        auto* b = d.next();
        if (!b || b[1] != 2 || b[0] < 9 || le16(b + 2) != left)
            return false;
        while ((b = d.next()))
            if ((b[1] == 4 && b[0] < 9) || (b[1] == 5 && b[0] < 7))
                return false;
        return !d.left;
    }
};

struct Choice {
    tunix_usb_audio_open pipe{};
    tunix_audio_config config{};
    unsigned maximum{}, stride{}, score{};

    /// Every batch starts on a frame boundary. For fractional rates this
    /// distributes e.g. 441 frames over ten full-speed service intervals.
    unsigned packet_size(unsigned i) const {
        const auto n = pipe.packets;
        return stride * (uint64_t(i + 1) * config.period / n - uint64_t(i) * config.period / n);
    }
};

inline unsigned gcd(unsigned a, unsigned b) {
    while (b) {
        unsigned t = a % b;
        a = b;
        b = t;
    }
    return a;
}

struct Alternate {
    const uint8_t *iface{}, *as{}, *format{}, *ep{};
    bool programmable{};

    bool parse(const uint8_t* b, Descriptors body) {
        iface = b;
        if (!b[3] || b[4] != 1 || b[5] != 1 || b[6] != 2 || (b[7] && b[7] != 0x20))
            return false;
        while ((b = body.next()) && b[1] != 4) {
            if (b[1] == 0x24 && b[0] >= 3) {
                if (b[2] == 1)
                    as = b;
                if (b[2] == 2)
                    format = b;
            } else if (b[1] == 5) {
                if (ep)
                    return false;
                ep = b;
            } else if (ep && !iface[7] && b[1] == 0x25 && b[0] >= 7 && b[2] == 1) {
                programmable = b[3] & 1;
            }
        }
        if (!as || !format || !ep || format[0] < 6 || format[3] != 1 || !ep[6] || ep[6] > 16 ||
            (ep[3] & 0x33) != 1 || !(ep[2] & 15))
            return false;
        // Asynchronous OUT requires explicit or implicit feedback. Never
        // approximate an asynchronous sink with a host-paced packet clock.
        if (!(ep[2] & 128) && (ep[3] & 12) != 8 && (ep[3] & 12) != 12)
            return false;
        return iface[7] ? as[0] >= 16 && as[5] == 1 && (as[6] & 1)
                        : as[0] >= 7 && le16(as + 5) == 1 && format[0] >= 8;
    }

    /// Resolve bTerminalLink within the same audio function. An ambiguous
    /// entity or a selector/multiplier is not a readable Clock Source.
    bool source(Descriptors desc, tunix_usb_audio_clock& clock) const {
        bool in_group = true, ac = false;
        unsigned control = 0;
        while (auto* b = desc.next()) {
            if (b[1] == 11 && b[0] >= 8) {
                in_group = iface[2] >= b[2] && iface[2] < b[2] + b[3];
                ac = false;
            } else if (b[1] == 4) {
                ac = in_group && !b[3] && b[5] == 1 && b[6] == 1 && b[7] == 0x20;
                control = b[2];
            } else if (ac && b[1] == 0x24 && b[0] >= 9 && b[3] == as[3] &&
                       ((b[2] == 2 && !(ep[2] & 128)) || (b[2] == 3 && (ep[2] & 128)))) {
                if (clock.clock)
                    return false;
                clock.control = control;
                clock.clock = b[b[2] == 2 ? 7 : 8];
            }
        }
        return clock.clock;
    }

    unsigned fixed_rate() const {
        const unsigned count = format[7];
        if (!count) {
            if (format[0] < 14)
                return 0;
            const auto lo = le24(format + 8), hi = le24(format + 11);
            if (!lo || hi < lo || (lo != hi && !programmable))
                return 0;
            return lo <= 48000 && hi >= 48000 ? 48000 : lo;
        }
        if (8 + 3 * count > format[0] || (count > 1 && !programmable))
            return 0;
        for (unsigned i = 0; i < count; ++i)
            if (le24(format + 8 + 3 * i) == 48000)
                return 48000;
        return le24(format + 8);
    }

    void consider(const tunix_usb_audio_device& device, unsigned rate, Choice& best) const {
        const unsigned channels = iface[7] ? as[10] : format[4];
        const unsigned width = format[iface[7] ? 4 : 5];
        const unsigned bits = format[iface[7] ? 5 : 6];
        // UAC signed 24-in-32 is left justified, like signed 32-bit PCM.
        // Select the packed modes first to preserve the advertised precision.
        const unsigned encoding = width == 2 && bits == 16                   ? TU_AUDIO_S16
                                  : width == 3 && bits == 24                 ? TU_AUDIO_S24
                                  : width == 4 && (bits == 32 || bits == 24) ? TU_AUDIO_S32
                                                                             : 0;
        const auto hz = device.intervals_per_second;
        const unsigned frame = channels * width;
        const unsigned packet = le16(ep + 4), burst = packet >> 11, base = packet & 2047;
        if (!rate || !channels || !encoding || !hz || !base ||
            (hz == 1000 ? burst || base > 1023 || ep[6] > 13
                        : hz != 8000 || burst > 2 || base > 1024))
            return;
        const unsigned maximum = base * (burst + 1);
        const unsigned step = 1u << (ep[6] - 1);
        const auto numerator = uint64_t(rate) * step;
        if (((numerator + hz - 1) / hz) * frame > maximum)
            return;

        // Aim for a 5 ms period, rounded to an integral number of USB and
        // audio frames. Fit at least two batches in the host's actual window.
        const auto quantum = hz / gcd(hz, numerator % hz);
        const auto target = (hz + 200 * step - 1) / (200 * step);
        const auto packets = ((target + quantum - 1) / quantum) * quantum;
        const auto depth = device.window / packets;
        if (depth < 2)
            return;
        const auto period = unsigned(numerator * packets / hz);
        const unsigned score = (channels == 2   ? 32
                                : channels == 1 ? 16
                                                : 8) +
                               (rate == 48000 ? 4 : 0) +
                               (width == 2   ? 3
                                : width == 3 ? 2
                                             : 1);
        if (score <= best.score)
            return;
        best.score = score;
        best.maximum = maximum;
        best.stride = frame;
        best.pipe = {device.id, iface[2],
                     iface[3],  ep[2],
                     iface[7],  programmable ? rate : 0,
                     packets,   depth > 3 ? 3u : depth};
        auto& c = best.config;
        c.direction = (ep[2] & 128) ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
        // USB Audio 2.0 and WAVE use the same first 18 speaker positions.
        // Do not reinterpret raw or unnamed multichannel inputs as surround.
        const unsigned layout = iface[7] ? le16(as + 11) | (le16(as + 13) << 16) : 0;
        const auto mask = !(layout & ~0x3ffffu) && unsigned(__builtin_popcount(layout)) == channels
                              ? layout
                          : channels == 2 ? 3u
                                          : 0u;
        c.format = {rate, channels, encoding, mask};
        c.period = period;
        c.capacity = period * 4;
    }
};

/// Called for each independent streaming interface. Read a UAC2 clock once
/// for consecutive alternates using it. Never change a shared clock here.
template <class Rate>
Choice select(const tunix_usb_audio_device& device, Descriptors all, uint8_t number, Rate rate) {
    Choice result{};
    Descriptors scan = all;
    tunix_usb_audio_clock previous{};
    while (auto* b = scan.next()) {
        Alternate a{};
        if (b[1] != 4 || b[2] != number || !a.parse(b, scan))
            continue;
        unsigned hz;
        if (a.iface[7]) {
            tunix_usb_audio_clock c{device.id, 0, 0, 0, 0};
            if (!a.source(all, c))
                continue;
            if (previous.clock != c.clock || previous.control != c.control) {
                c.frequency = rate(c);
                previous = c;
            }
            hz = previous.frequency;
        } else {
            hz = a.fixed_rate();
        }
        a.consider(device, hz, result);
    }
    return result;
}
} // namespace uac
