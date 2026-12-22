// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace raw_nic {
constexpr size_t header_size = 32, max_frame = 1514, max_message = header_size + max_frame;

enum Operation : uint16_t { info = 1, transmit = 2, receive = 3, queue_open = 4, statistics = 5, moderation = 6, counters = 7, rx_pressure = 8, queue_geometry = 9, rx_latency = 10, queue_capabilities = 11, reply = 0x8000 };

/** Optional one-shot statistics reply: little-endian policy u32 at 0; link u32
 * at 4 (valid/up/full-duplex bits 0/1/2, upper 16 bits speed in Mb/s); u64
 * TX-completed, RX-delivered, drops, interrupts and waits at offsets 8..40.
 * Counters reset with the exact service incarnation and are advisory samples.
 * RX pressure requests read with zero bytes or set sampling with one boolean.
 * Reply u64s count scans with a queued frame and no credit, scans with the
 * full RX ring and no credit, and scans with the full ring and posted credit.
 * Sampling starts disabled, counts persist until driver restart. RX latency
 * returns eight disjoint u64 episode buckets (upper bounds 8 us times powers
 * of four, then overflow), followed by the lifetime maximum in nanoseconds.
 * Moderation requests contain zero bytes to read or two bytes to set RAW16;
 * successful replies contain the two-byte actual value. Writes are root-only.
 */
struct Header {
    uint16_t operation;
    uint64_t instance, sequence;
    uint32_t bytes, error;
};

inline void put(uint8_t* p, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = uint8_t(value >> (8 * i));
}

inline uint64_t get(const uint8_t* p, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= uint64_t(p[i]) << (8 * i);
    return value;
}

inline void encode(uint8_t* output, Header h) {
    put(output, 0x43494e54, 4); // TNIC, little-endian, version 1.
    put(output + 4, 1, 2);
    put(output + 6, h.operation, 2);
    put(output + 8, h.instance, 8);
    put(output + 16, h.sequence, 8);
    put(output + 24, h.bytes, 4);
    put(output + 28, h.error, 4);
}

inline bool decode(const uint8_t* input, size_t size, Header& output) {
    if (size < header_size || get(input, 4) != 0x43494e54 || get(input + 4, 2) != 1)
        return false;
    const Header h{uint16_t(get(input + 6, 2)), get(input + 8, 8), get(input + 16, 8),
                   uint32_t(get(input + 24, 4)), uint32_t(get(input + 28, 4))};
    const auto op = h.operation & ~reply;
    if (op < info || op > queue_capabilities || !h.instance || !h.sequence || h.bytes > max_frame ||
        size != header_size + h.bytes || (h.error && (!(h.operation & reply) || h.bytes)))
        return false;
    if (!(h.operation & reply)) {
        const bool valid = op == rx_pressure ? h.bytes <= 1
                         : op == transmit    ? h.bytes >= 60
                         : (op == queue_open || op == queue_geometry || op == queue_capabilities) ? h.bytes == 4
                         : op == moderation  ? h.bytes == 0 || h.bytes == 2
                                             : h.bytes == 0;
        if (!valid) return false;
    }
    if ((h.operation & reply) && !h.error &&
        (op == queue_capabilities ? h.bytes != 24 : op == rx_latency ? h.bytes != 72
         : (op == counters || op == rx_pressure) ? h.bytes != 24
         : op == moderation ? h.bytes != 2
         : op == statistics ? h.bytes != 48
         : (op == queue_open || op == queue_geometry) ? h.bytes != 16
         : op == info       ? h.bytes != 8
         : op == transmit ? h.bytes != 0
                          : h.bytes < 60)) {
        return false;
    }
    output = h;
    return true;
}
}
