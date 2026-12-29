// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "display.hpp"
#include <tunix/hardware/hda.hpp>
#include <new>
#include <stdlib.h>

namespace sound::hda {
using namespace tunix::hda;

// HDA does not prescribe widget node numbers. Discover each function group
// from its root and traverse its connection lists from sink back to source.
// See Linux sound/hda/core/device.c for connection-list range encoding.
enum Widget { dac, adc, mixer, selector, pin };

enum Parameter : unsigned {
    nodes = 4,
    function_type = 5,
    widget_caps = 9,
    pcm = 10,
    formats_supported = 11,
    pin_caps = 12,
    amp_in = 13,
    connections = 14,
    power = 15,
    amp_out = 18
};

struct Node {
    unsigned caps{}, pins{}, config{};
    unsigned count{};
    // NIDs, connection indices and SET_CONNECT_SEL are 8-bit quantities.
    uint8_t source[256]{};
    bool used{};

    unsigned kind() const {
        return (caps >> 20) & 15;
    }

    bool digital() const {
        return caps & (1u << 9);
    }

    bool display() const {
        return kind() == pin && digital() && (pins & ((1u << 24) | (1u << 7)));
    }

    const char* jack(bool output) const {
        if (kind() != pin || ((config >> 30) & 3) == 1 || !(pins & (output ? 16 : 32)))
            return nullptr;
        if (digital())
            return output && display() ? "Display" : nullptr;
        switch ((config >> 20) & 15) {
        case 0:
            return output ? "Line out" : nullptr;
        case 1:
            return output ? "Speaker" : nullptr;
        case 2:
            return output ? "Headphones" : nullptr;
        case 8:
            return output ? nullptr : "Line in";
        case 9:
            return output ? nullptr : "Aux";
        case 10:
            return output ? nullptr : "Microphone";
        default:
            return nullptr;
        }
    }
};

/// Decode the HDA supported PCM bitmask into a converter format. Group
/// parameters apply unless the widget advertises its own format override.
inline uint16_t choose_format(unsigned support, bool stereo) {
    if (!(support & (1u << 17)))
        return 0;
    constexpr unsigned rates[]{8000,  11025, 16000, 22050,  32000, 44100,
                               48000, 88200, 96000, 176400, 192000};
    for (auto f : formats)
        for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); ++i)
            if ((support & (1u << i)) && rates[i] == f.rate)
                return f.wire | unsigned(stereo);
    return 0;
}

struct Allocation {
    uint16_t caps;
    unsigned in{}, out{};

    bool available(bool output) const {
        return output ? out < outputs(caps) : in < inputs(caps);
    }

    unsigned take(bool output) {
        return output ? inputs(caps) + out++ : in++;
    }
};

/// One transient view per function group. Failed transactions abort this
/// grant. Incomplete or unsupported paths never become mixer endpoints.
template <class Transport> class Codec {
    Transport& io_;
    unsigned address_, group_{}, first_{}, end_{};
    Node* graph_{};
    bool good_ = true;

    uint32_t verb(unsigned nid, unsigned command, unsigned argument = 0) {
        uint32_t response{};
        if (good_)
            good_ =
                io_.transfer((address_ << 28) | (nid << 20) | (command << 8) | argument, response);
        return response;
    }

    uint32_t get(unsigned nid, Parameter parameter) {
        return verb(nid, 0xf00, parameter);
    }

    Node& node(unsigned nid) {
        return graph_[nid - first_];
    }

    bool decode(unsigned id, Node& w) {
        w.caps = get(id, widget_caps);
        if (w.kind() == pin) {
            w.pins = get(id, pin_caps);
            w.config = verb(id, 0xf1c);
        }
        if (!(w.caps & 256))
            return good_;
        const unsigned list = get(id, connections);
        const unsigned width = list & 128 ? 16 : 8;
        const unsigned mask = 1u << (width - 1);
        uint32_t value = 0, previous = 0;
        for (unsigned i = 0; i < (list & 127); ++i) {
            if (i % (32 / width) == 0)
                value = verb(id, 0xf02, i);
            const auto target = value & (mask - 1);
            const bool range = value & mask;
            value >>= width;
            if (target > 255 || (range && (!previous || previous >= target)))
                return false;
            for (unsigned n = range ? previous + 1 : target; n <= target; ++n) {
                if (w.count == sizeof(w.source))
                    return false;
                w.source[w.count++] = uint8_t(n);
            }
            previous = target;
        }
        return good_;
    }

    uint32_t supported(unsigned id, bool display) {
        auto& w = node(id);
        auto owner = (w.caps & 16) ? id : group_;
        if (w.digital() != display || (display && !(w.caps & 1)) ||
            !(get(owner, formats_supported) & 1))
            return 0;
        return get(owner, pcm);
    }

    void amp(unsigned id, bool input, unsigned index) {
        const auto& w = node(id);
        if (!(w.caps & (input ? 2 : 4)))
            return;
        const auto gain = get(w.caps & 8 ? id : group_, input ? amp_in : amp_out) & 0x7f;
        // Set both channels to the published 0 dB offset. The mixer owns
        // application and device levels independently of this static path.
        verb(id, 0x300, (input ? 0x7000 : 0xb000) | (index << 8) | gain);
    }

    template <class Publish>
    bool route(unsigned sink, bool output, Allocation& free, Publish publish) {
        if (!free.available(output) || node(sink).used)
            return true;
        // Breadth first. A malformed connection cycle cannot expand the
        // traversal. A published path owns all its steering widgets.
        uint8_t parent[256]{}, choice[256]{}, queue[256]{};
        unsigned count = 1;
        parent[sink] = queue[0] = sink;
        for (unsigned at = 0; at < count; ++at) {
            const unsigned id = queue[at];
            auto& w = node(id);
            if (id != sink && (output ? w.kind() == dac : w.jack(false) != nullptr)) {
                const unsigned converter = output ? id : sink;
                const auto support = supported(converter, node(sink).display());
                const auto wire = choose_format(support, node(converter).caps & 1);
                if (!wire)
                    continue;
                const unsigned jack = output ? sink : id;
                const auto index = free.take(output);
                unsigned selection = 0;
                for (unsigned n = id;; n = parent[n]) {
                    auto& current = node(n);
                    current.used = true;
                    if (current.caps & 1024)
                        verb(n, 0x705); // D0
                    if (current.count > 1 && current.kind() != mixer)
                        verb(n, 0x701, selection);
                    amp(n, true, selection);
                    amp(n, false, 0);
                    if (n == sink)
                        break;
                    selection = choice[n];
                }
                auto& port = node(jack);
                auto pin_control = output ? 0x40 : 0x20;
                if (output && ((port.config >> 20) & 15) == 2 && (port.pins & 8))
                    pin_control |= 0x80;
                if (!output && ((port.config >> 20) & 15) == 10) {
                    const auto refs = port.pins >> 8;
                    pin_control |= refs & 16 ? 4 : refs & 2 ? 1 : 0;
                }
                verb(jack, 0x707, port.display() ? 0 : pin_control);
                if (output && !port.display() && (port.pins & (1u << 16)))
                    verb(jack, 0x70c, 2);
                const auto tag_id = tag(free.caps, index) << 4;
                verb(converter, 0x706, tag_id);
                verb(converter, 0x200, wire);
                if (!good_ || verb(converter, 0xf06) != tag_id || verb(converter, 0xa00) != wire ||
                    !good_)
                    return false;
                return publish(
                    index, wire, port.jack(output),
                    DisplayPin{address_, jack, converter, port.display() ? support : 0, port.pins});
            }
            if (id != sink && w.kind() != selector && w.kind() != mixer)
                continue;
            for (unsigned k = 0; k < w.count; ++k) {
                const unsigned s = w.source[k];
                // An input amp has a four-bit selector. Never alias an
                // inaccessible input onto the first channel.
                if (s < first_ || s >= end_ || parent[s] || node(s).used ||
                    ((w.caps & 2) && k >= 16))
                    continue;
                choice[s] = k;
                parent[s] = id;
                queue[count++] = s;
            }
        }
        return good_;
    }

public:
    Codec(Transport& io, unsigned address) : io_(io), address_(address) {}

    ~Codec() {
        ::free(graph_);
    }

    Codec(const Codec&) = delete;

    template <class Publish> bool enumerate(Allocation& free, Publish publish) {
        const auto groups = get(0, nodes);
        const auto start = (groups >> 16) & 255;
        const auto end = start + (groups & 255);
        if (!start || end > 256)
            return false;
        for (group_ = start; group_ < end; ++group_) {
            if ((get(group_, function_type) & 255) != 1)
                continue;
            if (get(group_, power) & 1)
                verb(group_, 0x705);
            const auto list = get(group_, nodes);
            first_ = (list >> 16) & 255;
            end_ = first_ + (list & 255);
            if (!first_ || first_ < end || end_ > 256)
                return false;
            if (end_ == first_)
                continue;
            ::free(graph_);
            graph_ = static_cast<Node*>(calloc(end_ - first_, sizeof(Node)));
            if (!graph_)
                return false;
            for (unsigned i = first_; i < end_; ++i)
                if (!decode(i, *new (&node(i)) Node{}))
                    return false;
            for (unsigned i = first_; i < end_; ++i) {
                auto& w = node(i);
                if (!w.display() && w.jack(true) && !route(i, true, free, publish))
                    return false;
                if (w.kind() == adc && !route(i, false, free, publish))
                    return false;
            }
            for (unsigned i = first_; i < end_; ++i)
                if (node(i).display() && node(i).jack(true) && !route(i, true, free, publish))
                    return false;
        }
        return good_;
    }
};
} // namespace sound::hda
