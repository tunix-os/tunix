// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>

namespace kernel::ahci {

/// End of the register block for the highest PI bit, including holes.
constexpr size_t port_register_bytes(uint32_t implemented) {
    return implemented ? 0x100 + (32 - __builtin_clz(implemented)) * 0x80 : 0;
}

/// Number of addressable port positions up to the highest implemented PI bit.
/// Reject BARs too short to contain that port's complete register block.
constexpr unsigned port_span(uint32_t implemented, size_t mapped_bytes) {
    if (!implemented)
        return 0;
    const unsigned span = 32 - __builtin_clz(implemented);
    return mapped_bytes >= port_register_bytes(implemented) ? span : 0;
}

struct Identity {
    block::Geometry geometry{};
    bool flush_ext = false;
    char model[41]{};  ///< ATA word-swapped model, trimmed and NUL-terminated.
    char serial[21]{}; ///< ATA word-swapped serial, descriptive rather than authority.
};

// IDENTIFY data is little-endian bytes, not an aligned host word array.
bool identify(const uint8_t* data, size_t bytes, Identity&);

// Already mapped IOVA extents supplied by a trusted driver. Encoding these
// descriptors never grants mappings or transfers ownership of their backing.
struct Segment {
    uint64_t address;
    uint32_t bytes;
};

struct Prdt {
    uint32_t low, high, reserved, count;
};

static_assert(sizeof(Prdt) == 16);

// One control page contains the command list, received FIS, then a command
// table aligned to 128 bytes. Its 168 PRDs match Linux AHCI_MAX_SG.
constexpr size_t table_offset = 1024 + 256;
constexpr size_t max_segments = (4096 - table_offset - 128) / sizeof(Prdt);

struct Command {
    uint8_t fis[64]{};
    const Prdt* prdt = nullptr; ///< Borrowed until synchronous issue returns.
    uint16_t flags = 0, entries = 0;
};

// Output changes only on success. The driver copies into a 128-byte-aligned
// command table and supplies CTBA separately. Address width follows HBA CAP.S64A.
bool encode(const Identity&, const block::Request&, const Segment*, size_t count, bool address64,
            Command&, Prdt* descriptors, size_t descriptor_capacity);
}
