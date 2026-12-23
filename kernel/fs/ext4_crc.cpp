// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext4.hpp>

namespace kernel::ext4 {
namespace {
// SSE4.2 CRC32C uses general registers. memcpy allows an unaligned word at
// any byte offset, including a block ending immediately before an unmapped page.
inline uint64_t update(uint64_t state, const uint8_t* p) {
    uint64_t word;
    __builtin_memcpy(&word, p, sizeof(word));
    asm("crc32q %1,%0" : "+r"(state) : "rm"(word));
    return state;
}

// Advancing a CRC by zero bytes is linear over XOR. Precompute the effect
// of each nibble, using 512 bytes per span and no vector state in the VFS.
struct Shift {
    uint32_t table[8][16]{};

    static constexpr uint32_t step(uint32_t crc) {
        return (crc >> 1) ^ ((crc & 1) ? 0x82f63b78u : 0u); // Reflected Castagnoli.
    }

    consteval explicit Shift(size_t span) {
        uint32_t contribution = 1u << 31;
        for (size_t i = 0; i < span * 8; ++i)
            contribution = step(contribution);
        // One extra zero bit moves the original basis bit one place right.
        for (unsigned bit = 32; bit--;) {
            for (unsigned value = 1; value < 16; ++value)
                if (value & (1u << (bit % 4)))
                    table[bit / 4][value] ^= contribution;
            contribution = step(contribution);
        }
    }

    uint32_t apply(uint32_t crc) const {
        uint32_t result = 0;
#pragma GCC unroll 8
        for (unsigned i = 0; i < 8; ++i)
            result ^= table[i][(crc >> (4 * i)) & 15];
        return result;
    }
};

// Divide each common block size into three equal word-aligned streams.
// A short serial tail also covers checksums excluding the final metadata fields.
struct Split {
    size_t span;
    Shift shift;

    consteval explicit Split(size_t block)
        : span(block / (3 * sizeof(uint64_t)) * sizeof(uint64_t)), shift(span) {}
};

constexpr Split small(1024), medium(2048), large(4096);

inline uint32_t update32(uint32_t seed, const uint8_t* p) {
    uint32_t word;
    __builtin_memcpy(&word, p, sizeof(word));
    asm("crc32l %1,%0" : "+r"(seed) : "rm"(word));
    return seed;
}

uint32_t serial(uint64_t state, const uint8_t* p, size_t length) {
    // Keep one word loop for both fixed-size inode fields and variable tails.
#pragma GCC unroll 8
    while (length >= 8) {
        state = update(state, p);
        p += 8;
        length -= 8;
    }
    auto tail = uint32_t(state);
    if (length & 4) {
        tail = update32(tail, p);
        p += 4;
    }
    if (length & 2) {
        uint16_t word;
        __builtin_memcpy(&word, p, sizeof(word));
        asm("crc32w %1,%0" : "+r"(tail) : "rm"(word));
        p += 2;
    }
    if (length & 1)
        asm("crc32b %1,%0" : "+r"(tail) : "rm"(*p));
    return tail;
}

// Both split records and independent JBD2 payloads can issue a word
// from another stream while the previous CRC result is still pending.
void update_three(CrcStream (&streams)[3], size_t bytes) {
    uint64_t a = streams[0].state, b = streams[1].state, c = streams[2].state;
    for (size_t i = 0; i < bytes; i += 8) {
        a = update(a, streams[0].data + i);
        b = update(b, streams[1].data + i);
        c = update(c, streams[2].data + i);
    }
    streams[0].state = a;
    streams[1].state = b;
    streams[2].state = c;
}

// Keep the merge tables and their extra registers out of the path for
// short fields, particularly UUIDs, inode numbers and journal sequences.
[[gnu::noinline]] uint32_t parallel(uint32_t state, const uint8_t* p, size_t length) {
    while (length >= 3 * small.span) {
        const auto& split = length >= 3 * large.span    ? large
                            : length >= 3 * medium.span ? medium
                                                        : small;
        const size_t span = split.span;
        // Only the first stream starts with the caller's seed. Join in
        // byte order, shifting the prefix once for each stream appended.
        CrcStream streams[3]{{p, state}, {p + span, 0}, {p + 2 * span, 0}};
        update_three(streams, span);
        state = split.shift.apply(streams[0].state) ^ streams[1].state;
        state = split.shift.apply(state) ^ streams[2].state;
        p += 3 * span;
        length -= 3 * span;
    }
    return serial(state, p, length);
}
}

uint32_t crc(uint32_t seed, const void* bytes, size_t length) {
    auto* p = static_cast<const uint8_t*>(bytes);
    if (length == sizeof(uint32_t)) // Inode number, generation or journal sequence.
        return update32(seed, p);
    if (length < 3 * small.span)
        return serial(seed, p, length);
    return parallel(seed, p, length);
}

void crc_three(CrcStream (&streams)[3], size_t length) {
    const auto full = length & ~size_t(7);
    update_three(streams, full);
    if (full != length)
        for (auto& stream : streams)
            stream.state = serial(stream.state, stream.data + full, length - full);
}
}
