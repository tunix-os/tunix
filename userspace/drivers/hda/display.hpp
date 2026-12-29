// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <string.h>

namespace sound::hda {
// Hardware protocol references: Intel High Definition Audio 1.0a, HDMI
// extensions; Linux include/drm/drm_eld.h and sound/hda/codecs/hdmi/{eld,
// hdmi}.c. The display owner supplies ELD (EDID-like data) to the codec.
// Never infer an HDA pin from a GPU's PCI address or a connector ordinal.
struct Eld {
    // The ELD byte index occupies one verb payload byte.
    uint8_t bytes[256]{};
    unsigned size{};

    bool operator==(const Eld& other) const {
        return size == other.size && !memcmp(bytes, other.bytes, size);
    }

    bool dp() const {
        return (bytes[5] & 12) == 4;
    }

    unsigned length() const {
        return bytes[4] & 31;
    }

    void label(char (&name)[17]) const {
        unsigned i = 0;
        for (; i < length() && i + 1 < sizeof(name); ++i) {
            const auto c = bytes[20 + i];
            name[i] = (c >= 32 && c < 127) ? char(c) : '?';
        }
        while (i && name[i - 1] == ' ')
            --i;
        name[i] = 0;
    }

    /// Return the converter PCM bits common to the sink's stereo LPCM
    /// short audio descriptors. Never union a compressed format's rates
    /// with a different descriptor's channel count or sample depths.
    uint32_t supported() const {
        const unsigned count = bytes[5] >> 4;
        if (size < 20 || size != 4 + 4u * bytes[2] || size > sizeof(bytes) ||
            (bytes[0] >> 3) != 2 || (bytes[5] & 12) > 4 || length() > 16 ||
            20 + length() + count * 3 > size)
            return 0;
        uint32_t rates = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto* sad = bytes + 20 + length() + 3 * i;
            if ((sad[0] >> 3) == 1 && (sad[0] & 7) && (sad[2] & 1))
                rates |= (sad[1] & 127u) << 4; // 32 kHz through 192 kHz.
        }
        return rates ? rates | (1u << 17) : 0;
    }

    /// Audio InfoFrame for stereo PCM. Sample width and rate come from
    /// the stream. DisplayPort omits HDMI's checksum byte.
    void packet(uint8_t (&frame)[14]) const {
        memset(frame, 0, sizeof(frame));
        frame[0] = 0x84;
        frame[1] = dp() ? 0x1b : 1;
        frame[2] = dp() ? 0x44 : 10;
        frame[dp() ? 3 : 4] = 1;
        if (!dp())
            frame[3] = uint8_t(0u - (frame[0] + frame[1] + frame[2] + frame[4]));
    }
};

/// Codec-owned end of a display link. A graphics modeset can invalidate
/// ELD between *any* two codec reads. Only publish a complete, stable copy.
/// Display drivers that require software power/clock handoff need their own
/// approved provider before the controller can be assigned.
struct DisplayPin {
    unsigned address{}, id{}, converter{};
    uint32_t support{};
    uint32_t caps{};

    template <class IO> bool read(IO& io, Eld& result) const {
        auto verb = [&](unsigned op, unsigned arg, uint32_t& v) {
            return io.transfer((address << 28) | (id << 20) | (op << 8) | arg, v);
        };
        result = {};
        uint32_t status;
        constexpr uint32_t ready = (1u << 31) | (1u << 30); // Present and ELD valid.
        if (!verb(0xf09, 0, status))
            return false;
        if ((status & ready) != ready)
            return true;
        uint32_t capacity;
        if (!verb(0xf2e, 8, capacity))
            return false;
        if (capacity < 20 || capacity > sizeof(result.bytes))
            return true;
        unsigned total = 4;
        for (unsigned i = 0; i < total; ++i) {
            uint32_t data;
            if (!verb(0xf2f, i, data))
                return false;
            if (!(data & (1u << 31)))
                return true;
            result.bytes[i] = uint8_t(data);
            if (i == 2) {
                total = 4 + 4 * unsigned(result.bytes[2]);
                if (total > capacity || total < 20)
                    return true;
            }
        }
        if (!verb(0xf09, 0, status))
            return false;
        if ((status & ready) == ready && (caps & (result.dp() ? 1u << 24 : 1u << 7)))
            result.size = total;
        return true;
    }

    template <class IO> bool set(IO& io, const Eld& sink, uint16_t wire) const {
        auto write = [&](unsigned nid, unsigned op, unsigned value = 0) {
            uint32_t ignored;
            return io.transfer((address << 28) | (nid << 20) | (op << 8) | value, ignored);
        };
        // Mute first. Packet 0 is the Audio InfoFrame. Reset the byte index
        // before each transmit-mode change. Keep unrelated packets untouched.
        if (!write(id, 0x707) || !write(converter, 0x70d) || !write(id, 0x730) || !write(id, 0x732))
            return false;
        if (!wire)
            return true;
        if (!write(converter, 0x200, wire) || !write(converter, 0x72d, 1))
            return false;
        for (unsigned slot = 0; slot < 8; ++slot) {
            const auto channel = slot < 2 ? slot : 15;
            if (!write(id, 0x734, (channel << 4) | slot))
                return false;
        }
        uint8_t frame[14];
        sink.packet(frame);
        if (!write(id, 0x730))
            return false;
        for (auto byte : frame)
            if (!write(id, 0x731, byte))
                return false;
        return write(id, 0x730) && write(id, 0x732, 0xc0) && write(converter, 0x70d, 1) &&
               write(id, 0x707, 0x40);
    }
};
} // namespace sound::hda
