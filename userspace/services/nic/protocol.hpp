#pragma once
#include <stddef.h>
#include <stdint.h>

namespace raw_nic {
constexpr size_t header_size = 32, max_frame = 1514, max_message = header_size + max_frame;

enum Operation : uint16_t { info = 1, transmit = 2, receive = 3, queue_open = 4, reply = 0x8000 };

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
    if (op < info || op > queue_open || !h.instance || !h.sequence || h.bytes > max_frame ||
        size != header_size + h.bytes || (h.error && (!(h.operation & reply) || h.bytes)))
        return false;
    if (!(h.operation & reply) && (h.error || (op == transmit ? h.bytes < 60 : op == queue_open ? h.bytes != 4 : h.bytes != 0)))
        return false;
    if ((h.operation & reply) && !h.error &&
        (op == queue_open ? h.bytes != 16
         : op == info       ? h.bytes != 8
         : op == transmit ? h.bytes != 0
                          : h.bytes < 60)) {
        return false;
    }
    output = h;
    return true;
}
}
