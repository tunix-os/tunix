#pragma once
#include <stdint.h>

namespace kernel::ext2::htree {
constexpr uint32_t indexed = 0x1000;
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
    uint8_t data[4096]{};
    unsigned base = 0, count = 0, limit = 0;
    uint32_t lower = 0;
    long check(unsigned block_bytes, uint32_t blocks, bool root, uint32_t floor = 0);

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

/** Bounded root plus one internal level. Ext4 large_dir/checksum layouts are refused. */
struct Cursor {
    Index root, node;
    Reader io{};
    unsigned bytes = 0, blocks = 0, level = 0, r = 0, n = 0, version = 0;
    long open(Reader, unsigned block_bytes, unsigned blocks, uint32_t inode, bool unsigned_hash);
    long first();
    long seek(uint32_t hash);
    long next(); ///< 1 next leaf, 0 end, negative error.

    uint32_t block() const {
        return level ? node.block(n) : root.block(r);
    }

    uint32_t key() const {
        return level ? node.key(n) : root.key(r);
    }

    long load();
};
}
