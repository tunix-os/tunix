// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/xhci_context.hpp>

namespace kernel::usb::xhci {
bool address_context(void* buffer, size_t bytes, bool wide, DeviceRoute route, uint64_t ep0_ring,
                     uint16_t max_packet) {
    const size_t stride = wide ? 64 : 32;
    if (!buffer || (uintptr_t(buffer) & 63) || bytes < 33 * stride || !route.root_port ||
        !route.speed_id || route.speed_id > 15 || route.route > 0xfffff ||
        bool(route.tt_slot) != bool(route.tt_port) || (route.multiple_tt && !route.tt_slot) ||
        !ep0_ring || (ep0_ring & 15) ||
        (max_packet != 8 && max_packet != 16 && max_packet != 32 && max_packet != 64 &&
         max_packet != 512))
        return false;
    // Route strings cannot skip an ancestor; saturation to port 15 is the
    // caller's job after validating the actual hub port number.
    bool ended = false;
    for (unsigned depth = 0; depth < 5; ++depth) {
        const auto port = (route.route >> (depth * 4)) & 15;
        if (ended && port)
            return false;
        ended |= port == 0;
    }
    auto* words = static_cast<uint32_t*>(buffer);
    for (size_t i = 0; i < 33 * stride / 4; ++i)
        words[i] = 0;
    words[1] = 3; // Add Slot and endpoint zero, no Drop flags.
    auto* slot = words + stride / 4;
    slot[0] = route.route | (uint32_t(route.speed_id) << 20) | (1u << 27) |
              (route.multiple_tt ? 1u << 25 : 0);
    slot[1] = uint32_t(route.root_port) << 16;
    slot[2] = route.tt_slot | (uint32_t(route.tt_port) << 8);
    auto* endpoint = words + 2 * stride / 4;
    endpoint[1] = (3u << 1) | (4u << 3) | (uint32_t(max_packet) << 16);
    endpoint[2] = uint32_t(ep0_ring) | 1; // Initial dequeue cycle = 1.
    endpoint[3] = ep0_ring >> 32;
    endpoint[4] = 8; // Average TRB length: setup packet.
    return true;
}

bool interrupt_context(void* buffer, size_t bytes, bool wide, const void* slot_context, Speed speed,
                       EndpointDescription e, uint64_t ring) {
    const size_t stride = wide ? 64 : 32;
    const unsigned packet = e.packet & 0x7ff, burst = (e.packet >> 11) & 3;
    if (!buffer || (uintptr_t(buffer) & 63) || bytes < 33 * stride || !slot_context ||
        (uintptr_t(slot_context) & 3) || !(e.address & 15) || (e.address & 0x70) ||
        (e.attributes & 3) != 3 || !e.interval || !packet || burst == 3 || (e.packet & 0xe000) ||
        !ring || (ring & 15))
        return false;
    unsigned interval;
    if (speed == Speed::high) {
        if (e.interval > 16 || packet > 1024)
            return false;
        interval = e.interval - 1;
    } else if (speed == Speed::full || speed == Speed::low) {
        if (burst || packet > (speed == Speed::low ? 8u : 64u))
            return false;
        interval = 3;
        for (unsigned n = e.interval; n > 1; n >>= 1)
            ++interval;
    } else
        return false;
    const unsigned index = (e.address & 15) * 2 + (e.address >> 7);
    auto* words = static_cast<uint32_t*>(buffer);
    const auto* slot = static_cast<const uint32_t*>(slot_context);
    for (size_t i = 0; i < 33 * stride / 4; ++i)
        words[i] = 0;
    words[1] = 1u | (1u << index);
    // Only defined software input fields are copied, never output state/address.
    auto* input_slot = words + stride / 4;
    const unsigned entries = (slot[0] >> 27) > index ? slot[0] >> 27 : index;
    input_slot[0] = (slot[0] & 0x07ffffff) | (entries << 27);
    input_slot[1] = slot[1];
    input_slot[2] = slot[2];
    auto* ep = words + (index + 1) * stride / 4;
    ep[0] = interval << 16;
    ep[1] = (3u << 1) | ((e.address & 128 ? 7u : 3u) << 3) | (burst << 8) | (packet << 16);
    ep[2] = uint32_t(ring) | 1;
    ep[3] = ring >> 32;
    ep[4] = packet | ((packet * (burst + 1)) << 16);
    return true;
}

bool isochronous_context(void* buffer, size_t bytes, bool wide, const void* slot_context,
                         Speed speed, EndpointDescription e, uint64_t ring) {
    const unsigned stride = wide ? 16 : 8;
    if (!buffer || (uintptr_t(buffer) & 63) || bytes < 33 * stride * 4 || !slot_context ||
        (uintptr_t(slot_context) & 3) || (ring & 15) || !(e.address & 15) || (e.address & 0x70) ||
        (e.attributes & 3) != 1 || !e.interval || e.interval > 16 || e.companion)
        return false;
    const unsigned packet = e.packet & 2047, burst = e.packet >> 11;
    if (!packet ||
        (speed == Speed::high ? packet > 1024 || burst > 2
                              : speed != Speed::full || packet > 1023 || burst || e.interval > 13))
        return false;
    const bool in = e.address & 128;
    const unsigned index = (e.address & 15) * 2 + in;
    auto* words = static_cast<uint32_t*>(buffer);
    const auto* slot = static_cast<const uint32_t*>(slot_context);
    for (unsigned i = 0; i < 33 * stride; ++i)
        words[i] = 0;
    const unsigned previous = slot[0] >> 27;
    unsigned entries = previous > index ? previous : index;
    if (!ring) {
        // No configured context above the highest still-enabled endpoint.
        while (entries > 1 && (entries == index || !(slot[entries * stride] & 7)))
            --entries;
        words[0] = 1u << index;
    }
    words[1] = ring ? 1u | (1u << index) : 1;
    words[stride] = (slot[0] & 0x07ffffff) | (entries << 27);
    words[stride + 1] = slot[1];
    words[stride + 2] = slot[2];
    if (!ring)
        return true;
    // xHCI 4.14.4 / 6.2.3. CErr must be zero. Full-speed service
    // intervals are in frames, high-speed intervals in microframes.
    auto* ep = words + (index + 1) * stride;
    ep[0] = (e.interval - 1u + (speed == Speed::full ? 3u : 0u)) << 16;
    ep[1] = ((in ? 5u : 1u) << 3) | (burst << 8) | (packet << 16);
    ep[2] = uint32_t(ring) | 1;
    ep[3] = ring >> 32;
    const auto esit = packet * (burst + 1);
    ep[4] = esit | (esit << 16);
    return true;
}

bool bulk_context(void* buffer, size_t bytes, bool wide, const void* slot_context, Speed speed,
                  EndpointDescription e, uint64_t ring) {
    const size_t stride = wide ? 16 : 8;
    if (!buffer || (uintptr_t(buffer) & 63) || bytes < 33 * stride * sizeof(uint32_t) ||
        !slot_context || (uintptr_t(slot_context) & 3) || !(e.address & 15) || (e.address & 0x70) ||
        e.attributes != 2 || !ring || (ring & 15))
        return false;
    const unsigned packet = e.packet;
    if (speed == Speed::super
            ? packet != 1024 || !e.companion || e.companion > 16
            : e.companion ||
                  (speed == Speed::high ? packet != 512
                                        : speed != Speed::full || (packet != 8 && packet != 16 &&
                                                                   packet != 32 && packet != 64)))
        return false;
    const bool in = e.address & 128;
    const unsigned index = (e.address & 15) * 2 + in;
    auto* words = static_cast<uint32_t*>(buffer);
    const auto* slot = static_cast<const uint32_t*>(slot_context);
    for (size_t i = 0; i < 33 * stride; ++i)
        words[i] = 0;
    words[1] = 1u | (1u << index);
    const unsigned previous = slot[0] >> 27;
    auto* input_slot = words + stride;
    input_slot[0] = (slot[0] & 0x07ffffff) | ((previous > index ? previous : index) << 27);
    input_slot[1] = slot[1];
    input_slot[2] = slot[2];
    auto* ep = words + (index + 1) * stride;
    const unsigned burst = e.companion ? e.companion - 1 : 0;
    ep[1] = (3u << 1) | ((in ? 6u : 2u) << 3) | (burst << 8) | (packet << 16);
    ep[2] = uint32_t(ring) | 1;
    ep[3] = ring >> 32;
    ep[4] = packet;
    return true;
}

}
