#pragma once
#include <kernel/block.hpp>

namespace kernel::ahci {
constexpr size_t max_segments = 32;

struct Identity {
    block::Geometry geometry{};
    bool flush_ext = false;
    char model[41]{}; ///< ATA word-swapped model, trimmed and NUL-terminated.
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

struct Command {
    uint8_t fis[64]{};
    Prdt prdt[max_segments]{};
    uint16_t flags = 0, entries = 0;
};

// Output changes only on success. The driver copies into a 128-byte-aligned
// command table and supplies CTBA separately. Address width follows HBA CAP.S64A.
bool encode(const Identity&, const block::Request&, const Segment*, size_t count, bool address64,
            Command&);
}
