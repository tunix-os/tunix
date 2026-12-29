// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/drivers/hda/codec.hpp"
#include <cassert>
#include <initializer_list>
#include <cstdio>

namespace {
// Synthetic codec. A mixer connects back to its selector as well as
// a DAC through a range. Moving the nodes also changes the command words.
struct Controller {
    unsigned address = 12, first = 42;
    bool digital{}, broken{}, lost{};
    uint32_t format{}, stream{}, selected{};
    uint32_t sense = 0xc0000000u;
    uint8_t packet[14]{};
    unsigned bytes{};
    bool transmit{};
    sound::hda::Eld eld;
    int missing = -1;

    bool transfer(uint32_t value, uint32_t& result) {
        using namespace sound::hda;
        assert((value >> 28) == address);
        const auto node = (value >> 20) & 255, op = (value >> 8) & 4095;
        const auto arg = value & 255;
        result = 0;
        if (lost)
            return false;
        if (op == 0xf00) {
            if (arg == nodes)
                result = node ? (first << 16) | 5 : (9u << 16) | 1;
            if (arg == function_type || arg == formats_supported)
                result = 1;
            if (arg == pcm)
                result = (1u << 17) | (1u << 6) | (1u << 5);
            if (arg == widget_caps) {
                const unsigned digital_bit = digital ? 512 : 0;
                if (node == first)
                    result = (pin << 20) | 256 | digital_bit;
                if (node == first + 1)
                    result = (selector << 20) | 256;
                if (node == first + 2)
                    result = (mixer << 20) | 256;
                if (node == first + 3)
                    result = (pin << 20);
                if (node == first + 4)
                    result = 1 | digital_bit;
            }
            if (arg == pin_caps && node == first)
                result = digital ? 0x1000094 : 16;
            if (arg == connections)
                result = node == first ? 1 : node == first + 1 ? 2 : 0x83;
            return true;
        }
        switch (op) {
        case 0xf1c:
            result = 1u << 20;
            break;
        case 0xf02:
            if (node == first)
                result = first + 1;
            else if (node == first + 1)
                result = (first + 2) << 8 | first;
            else if (arg == 0)
                result = ((first + 3) << 16) | (first + 1);
            else
                result = 0x8000 | (first + (broken ? 2 : 4));
            break;
        case 0xf09:
            result = sense;
            break;
        case 0xf2e:
            result = 128;
            break;
        case 0xf2f:
            result = int(arg) == missing ? 0 : 0x80000000 | eld.bytes[arg];
            break;
        case 0x730:
            bytes = 0;
            break;
        case 0x731:
            assert(bytes < sizeof(packet));
            packet[bytes++] = arg;
            break;
        case 0x732:
            transmit = arg;
            break;
        case 0x701:
            selected = arg;
            break;
        case 0x706:
            stream = arg;
            break;
        case 0xf06:
            result = stream;
            break;
        case 0xa00:
            result = format;
            break;
        default:
            if ((op >> 8) == 2)
                format = value & 65535;
        }
        return true;
    }
};

void digital(sound::hda::DisplayPin pin, Controller& io) {
    using namespace sound::hda;
    auto* e = io.eld.bytes;
    io.eld.size = 32;
    e[0] = 2 << 3;
    e[2] = 7;
    e[4] = 4;
    e[5] = 2 << 4;
    memcpy(e + 20, "TVT ", 4);
    // Compressed 48 kHz and stereo LPCM at 44.1. Do not claim 48 kHz.
    e[24] = 17;
    e[25] = 4;
    e[26] = 1;
    e[27] = 9;
    e[28] = 2;
    e[29] = 1;
    for (unsigned type : {0u, 4u}) {
        e[5] = (2 << 4) | type;
        Eld captured;
        assert(pin.read(io, captured) && captured == io.eld);
        assert(captured.dp() == (type == 4));
        char name[17];
        captured.label(name);
        assert(!strcmp(name, "TVT"));
        const auto wire = choose_format(pin.support & captured.supported(), true);
        assert(wire && rate(wire) == 44100);
        assert(pin.set(io, captured, wire) && io.format == wire && io.transmit);
        if (type)
            assert(io.packet[1] == 0x1b && io.packet[2] == 0x44 && io.packet[3] == 1);
        else {
            uint8_t sum = 0;
            for (auto byte : io.packet)
                sum += byte;
            assert(!sum && io.packet[4] == 1);
        }
        assert(pin.set(io, {}, 0) && !io.transmit);
        io.missing = 21;
        assert(pin.read(io, captured) && !captured.size);
        io.missing = -1;
        io.sense &= ~(1u << 30);
        assert(pin.read(io, captured) && !captured.size);
        io.sense |= (1u << 30);
    }
    e[2] = 5;
    Eld bad;
    assert(pin.read(io, bad) && !bad.supported());
    e[2] = 255;
    assert(pin.read(io, bad) && !bad.size);
    e[2] = 7;
    e[4] = 31;
    assert(pin.read(io, bad) && !bad.supported());
    e[4] = 4;
    e[29] = 6;
    assert(pin.read(io, bad) && !bad.supported());
}
} // namespace

void audio_hda() {
    using namespace sound::hda;
    for (bool display : {false, true}) {
        Controller io;
        if (display) {
            io.address = 2;
            io.first = 25;
            io.digital = true;
        }
        Allocation free{0x1200};
        unsigned seen = 0;
        auto publish = [&](unsigned index, uint16_t wire, const char*, DisplayPin pin) {
            assert(pin.address == io.address && pin.id == io.first &&
                   pin.converter == io.first + 4 && io.selected == 1);
            assert(index == 2 && io.stream == 16 && rate(wire) == 48000);
            assert(display == bool(pin.support));
            if (display)
                digital(pin, io);
            ++seen;
            return true;
        };
        assert(Codec(io, io.address).enumerate(free, publish) && seen == 1);
        io.broken = true;
        assert(!Codec(io, io.address).enumerate(free, publish));
        io.broken = false;
        io.lost = true;
        assert(!Codec(io, io.address).enumerate(free, publish));
    }
    std::puts(
        "audio: HDA topology, selector cycles, HDMI/DP ELD, route change and InfoFrames passed");
}
