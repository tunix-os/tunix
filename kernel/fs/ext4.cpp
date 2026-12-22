// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2.hpp>

namespace kernel::ext4 {
using namespace ext2::htree;

uint32_t crc(uint32_t seed, const void* bytes, size_t length) {
    // SSE4.2 CRC32 uses only general registers. The Tunix baseline guarantees it.
    auto* p = static_cast<const uint8_t*>(bytes);
    uint64_t state = seed;
    while (length >= 8) {
        uint64_t word;
        __builtin_memcpy(&word, p, 8);
        asm("crc32q %1,%0" : "+r"(state) : "r"(word));
        p += 8;
        length -= 8;
    }
    seed = uint32_t(state);
    while (length--)
        asm("crc32b %1,%0" : "+r"(seed) : "rm"(*p++));
    return seed;
}

uint32_t Checksums::inode_seed(uint32_t number, uint32_t generation) const {
    return crc(crc(seed, &number, 4), &generation, 4);
}

static bool high_checksum(const uint8_t* raw, unsigned bytes) {
    return bytes > 128 && u16(raw + 128) >= 4;
}

uint32_t Checksums::inode(uint32_t number, const uint8_t* raw, unsigned bytes) const {
    const uint16_t zero = 0;
    auto c = crc(inode_seed(number, u32(raw + 100)), raw, 124);
    c = crc(c, &zero, 2);
    if (!high_checksum(raw, bytes))
        return crc(c, raw + 126, bytes - 126) & 0xffff;
    c = crc(c, raw + 126, 4);
    return crc(crc(c, &zero, 2), raw + 132, bytes - 132);
}

bool Checksums::check_inode(uint32_t number, const uint8_t* raw, unsigned bytes) const {
    if (!enabled)
        return true;
    uint32_t expected = u16(raw + 124);
    if (high_checksum(raw, bytes))
        expected |= uint32_t(u16(raw + 130)) << 16;
    return expected == inode(number, raw, bytes);
}

void Checksums::seal_inode(uint32_t number, uint8_t* raw, unsigned bytes) const {
    if (!enabled)
        return;
    const auto sum = inode(number, raw, bytes);
    p16(raw + 124, sum);
    if (high_checksum(raw, bytes))
        p16(raw + 130, sum >> 16);
}

// Linux ext4_group_desc_csum skips the checksum field for the original
// uninit_bg format, unlike metadata_csum which hashes a zero placeholder.
static uint16_t crc16(uint16_t state, const uint8_t* p, unsigned n) {
    while (n--) {
        state ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            state = (state >> 1) ^ (state & 1 ? 0xa001 : 0);
    }
    return state;
}

void Checksums::enable_legacy(const uint8_t* uuid) {
    legacy = true;
    legacy_seed = crc16(0xffff, uuid, 16);
}

uint16_t Checksums::descriptor(uint32_t group, const uint8_t* raw) const {
    if (legacy) {
        auto sum = crc16(legacy_seed, reinterpret_cast<const uint8_t*>(&group), 4);
        return crc16(crc16(sum, raw, 30), raw + 32, descriptor_bytes - 32);
    }
    const uint16_t zero = 0;
    auto sum = crc(crc(seed, &group, 4), raw, 30);
    return uint16_t(crc(crc(sum, &zero, 2), raw + 32, descriptor_bytes - 32));
}

uint32_t Checksums::attribute(uint64_t block, const uint8_t* raw, unsigned bytes) const {
    const uint32_t zero = 0;
    const auto sum = crc(crc(seed, &block, 8), raw, 16);
    return crc(crc(sum, &zero, 4), raw + 20, bytes - 20);
}

bool Checksums::directory(uint32_t owner, const uint8_t* data, unsigned bytes, unsigned base,
                          uint32_t& result) const {
    if (base) {
        const unsigned count = u16(data + base + 2), limit = u16(data + base);
        if (!count || count > limit || limit != (bytes - base - index_tail) / 8 ||
            u32(data + bytes - index_tail))
            return false;
        const uint64_t zero = 0;
        result = crc(crc(owner, data, base + count * 8), &zero, 8);
    } else {
        const auto* tail = data + bytes - leaf_tail;
        if (u32(tail) || u32(tail + 4) != 0xde00000c)
            return false;
        result = crc(owner, data, bytes - leaf_tail);
    }
    return true;
}

OrphanFile::~OrphanFile() {
    reset();
}

void OrphanFile::reset() {
    ext2::detail::deallocate(blocks);
    blocks = nullptr;
    count = entries = seed = 0;
    available = UINT32_MAX;
}

bool OrphanFile::prepare(uint32_t n, unsigned bytes, uint32_t inode_seed) {
    if (!n || blocks)
        return false;
    blocks = static_cast<Block*>(ext2::detail::allocate(size_t(n) * sizeof(Block), alignof(Block)));
    if (!blocks)
        return false;
    count = n;
    entries = (bytes - orphan_tail) / 4;
    seed = inode_seed;
    available = 0;
    for (uint32_t i = 0; i < n; ++i)
        blocks[i] = {0, i + 1 == n ? UINT32_MAX : i + 1, uint16_t(entries), 0};
    return true;
}

uint32_t OrphanFile::checksum(uint64_t block, const uint8_t* data) const {
    return crc(crc(seed, &block, sizeof(block)), data, entries * 4);
}

void OrphanFile::publish(uint64_t slot, bool add) {
    const auto index = uint32_t(slot / entries);
    auto& b = blocks[index];
    if (add) {
        b.hint = (slot % entries + 1) % entries;
        // Selection always fills the head before moving to the next block.
        if (!--b.free)
            available = b.next;
    } else {
        b.hint = slot % entries;
        if (!b.free++) {
            b.next = available;
            available = index;
        }
    }
}

Zones::~Zones() {
    reset();
}

void Zones::reset() {
    ext2::detail::deallocate(zones_);
    zones_ = nullptr;
    count_ = capacity_ = sorted_ = 0;
}

bool Zones::add(Zone z) {
    if (count_ == capacity_) {
        const size_t n = capacity_ ? capacity_ * 2 : 16;
        if (n <= capacity_ || n > SIZE_MAX / sizeof(Zone))
            return false;
        auto* next = static_cast<Zone*>(ext2::detail::allocate(n * sizeof(Zone), alignof(Zone)));
        if (!next)
            return false;
        if (count_)
            __builtin_memcpy(next, zones_, count_ * sizeof(Zone));
        ext2::detail::deallocate(zones_);
        zones_ = next;
        capacity_ = n;
    }
    zones_[count_++] = z;
    return true;
}

bool Zones::seal() {
    if (sorted_ == count_)
        return true;
    // System files append a small number of extents after the group geometry
    // has been checked. Sort only those extents and merge from the right.
    // Under memory pressure the whole table can still be sorted in place.
    const auto extra = count_ - sorted_;
    auto* tail =
        sorted_ && extra < sorted_
            ? static_cast<Zone*>(ext2::detail::allocate(extra * sizeof(Zone), alignof(Zone)))
            : nullptr;
    auto* entries = zones_ + (tail ? sorted_ : 0);
    const auto count = tail ? extra : count_;
    // In-place heap sort bounds both stack use and work on adversarial group layouts.
    auto sift = [&](size_t i, size_t n) {
        const auto tmp = entries[i];
        while (2 * i + 1 < n) {
            auto child = 2 * i + 1;
            if (child + 1 < n && entries[child + 1].start > entries[child].start)
                ++child;
            if (entries[child].start <= tmp.start)
                break;
            entries[i] = entries[child];
            i = child;
        }
        entries[i] = tmp;
    };
    for (size_t i = count / 2; i--;)
        sift(i, count);
    for (size_t n = count; n > 1;) {
        const auto tmp = entries[--n];
        entries[n] = entries[0];
        entries[0] = tmp;
        sift(0, n);
    }
    if (tail) {
        __builtin_memcpy(tail, entries, extra * sizeof(Zone));
        size_t i = sorted_, j = extra;
        while (j) {
            const auto to = i + j - 1;
            if (i && zones_[i - 1].start > tail[j - 1].start)
                zones_[to] = zones_[--i];
            else
                zones_[to] = tail[--j];
        }
        ext2::detail::deallocate(tail);
    }
    uint64_t end = 0;
    for (size_t i = 0; i < count_; ++i) {
        if (zones_[i].start < end || !zones_[i].count)
            return false;
        end = uint64_t(zones_[i].start) + zones_[i].count;
    }
    sorted_ = count_;
    return true;
}

const Zone* Zones::lower(uint64_t block) const {
    size_t first = 0, last = sorted_;
    while (first < last) {
        const auto mid = (first + last) / 2;
        if (uint64_t(zones_[mid].start) + zones_[mid].count <= block)
            first = mid + 1;
        else
            last = mid;
    }
    return zones_ ? zones_ + first : nullptr;
}

const Zone* Zones::find(uint64_t block) const {
    const auto* z = lower(block);
    return z && z != zones_ + sorted_ && z->start <= block ? z : nullptr;
}
}
