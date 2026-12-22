// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::ext2::htree {
constexpr uint32_t indexed = 0x1000;
constexpr unsigned classic_levels = 2, large_levels = 3; // EXT4_HTREE_LEVEL[_COMPAT]
constexpr unsigned max_blocks = 1u << 28; // dx_entry.block reserves the upper four bits.
/** Traditional ext2 name hashes, including signed and unsigned byte variants. */
bool hash(const char*, unsigned bytes, const uint32_t seed[4], unsigned version, uint32_t& major);

inline uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

inline uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

inline void p16(uint8_t* p, uint16_t n) {
    p[0] = n;
    p[1] = n >> 8;
}

inline void p32(uint8_t* p, uint32_t n) {
    p16(p, n);
    p16(p + 2, n >> 16);
}

/** One copied, checked index block; no pointers into mutable cache backing. */
struct Index {
    uint8_t data[4096]; ///< Reader fills one complete filesystem block before validation.
    unsigned base = 0, count = 0, limit = 0;
    uint32_t lower = 0;
    long check(unsigned block_bytes, uint32_t blocks, bool root, uint32_t floor = 0,
               unsigned tail_bytes = 0);

    uint32_t key(unsigned n) const {
        return n ? u32(data + base + n * 8) : lower;
    }

    uint32_t block(unsigned n) const {
        return u32(data + base + n * 8 + 4);
    }

    unsigned seek(uint32_t hash) const;
};

/** Caller supplies stable logical directory blocks; errors propagate unchanged. */
struct Reader {
    void* context;
    long (*read)(void*, uint32_t, uint8_t*);
};

/** A checked path from the root to one leaf. Classic trees have at most
 * two index levels. Only LARGE_DIR authorizes the third. Keep the root local
 * and allocate the internal path on demand, outside of any spinlock. */
struct Cursor {
    Cursor() = default;
    Cursor(const Cursor&) = delete;
    Cursor& operator=(const Cursor&) = delete;
    ~Cursor();

    Index root;
    Reader io{};
    unsigned bytes = 0, blocks = 0, level = 0, version = 0, tail = 0;
    unsigned positions[large_levels]{};
    /// Validate the root and fund the exact path depth or return a negative errno.
    long open(Reader, unsigned block_bytes, unsigned blocks, uint32_t inode, bool unsigned_hash,
              unsigned tail_bytes = 0, bool large = false);
    long first();
    long seek(uint32_t hash);
    long next(); ///< 1 next leaf, 0 end, negative error.
    /// True if a separator at this or a parent level continues this hash.
    bool continues(uint32_t hash) const;

    Index& frame(unsigned depth) {
        return depth ? nodes_[depth - 1] : root;
    }

    const Index& frame(unsigned depth) const {
        return depth ? nodes_[depth - 1] : root;
    }

    /// Logical block of a checked frame, including block zero for the root.
    uint32_t location(unsigned depth) const {
        return depth ? frame(depth - 1).block(positions[depth - 1]) : 0;
    }

    uint32_t block() const {
        return location(level + 1);
    }

    uint32_t key() const {
        return frame(level).key(positions[level]);
    }

private:
    Index* nodes_ = nullptr;
    unsigned allocated_ = 0;
    long descend(unsigned from, const uint32_t* target);
};
}
