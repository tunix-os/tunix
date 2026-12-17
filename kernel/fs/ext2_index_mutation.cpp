/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2010, 2012 Zheng Liu <lz@freebsd.org>
 * Copyright (c) 2012, Vyacheslav Matyushin
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

// HTree split/growth algorithms adapted to Tunix's bounded prepared edits.
// No buffer is written to the backend until the enclosing mutation commits.
#include <kernel/ext2_mutation.hpp>

namespace kernel::ext2 {
namespace {
using htree::p16;
using htree::p32;
using htree::u16;
using htree::u32;

void copy(uint8_t* to, const uint8_t* from, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        to[i] = from[i];
}

void clear(uint8_t* p, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        p[i] = 0;
}

void internal_node(uint8_t* data, unsigned bytes, unsigned tail, const uint8_t* entries,
                   unsigned count) {
    clear(data, bytes);
    p16(data + 4, bytes);
    copy(data + 8, entries, count * 8);
    p16(data + 8, (bytes - 8 - tail) / 8);
    p16(data + 10, count);
}

// The first record stores count and capacity in place of the implicit low key.
void insert(uint8_t* entries, unsigned after, uint32_t hash, uint32_t block) {
    const auto count = u16(entries + 2);
    for (unsigned i = count; i > after + 1; --i)
        copy(entries + i * 8, entries + (i - 1) * 8, 8);
    p32(entries + (after + 1) * 8, hash);
    p32(entries + (after + 1) * 8 + 4, block);
    p16(entries + 2, count + 1);
}
}

long Mutator::append_directory(Inode& directory, uint32_t& logical, uint64_t& physical) {
    if (directory.size >= volume_.max_directory_size(directory))
        return -TU_ENOSPC;
    logical = uint32_t(directory.size / volume_.block_bytes_);
    if (auto e = ensure(directory, logical, physical, true))
        return e;
    directory.size += volume_.block_bytes_;
    return 0;
}

long Mutator::convert_index(Inode& directory) {
    const unsigned bytes = volume_.block_bytes_;
    auto* old = work_->index_old;
    if (auto e = volume_.read(directory, 0, old, bytes))
        return e;
    if (u32(old) != directory.number || u16(old + 4) != 12 || old[6] != 1 || old[8] != '.' ||
        old[18] != 2 || old[20] != '.' || old[21] != '.')
        return -TU_EIO;
    auto* leaf = work_->index_new;
    clear(leaf, bytes);
    unsigned used = 0, last = 0;
    for (unsigned at = 12; at < volume_.leaf_bytes();) {
        if (bytes - at < 8)
            return -TU_EIO;
        const auto* p = old + at;
        const unsigned record = u16(p + 4), length = volume_.incompat_ & 2 ? p[6] : u16(p + 6);
        if (record < 8 || record > bytes - at || length > record - 8)
            return -TU_EIO;
        if (at != 12 && u32(p)) {
            const unsigned size = (8 + length + 3) & ~3u;
            copy(leaf + used, p, size);
            p16(leaf + used + 4, size);
            last = used;
            used += size;
        }
        at += record;
    }
    p16(leaf + last + 4, volume_.leaf_bytes() - last);
    uint32_t logical;
    uint64_t physical;
    if (auto e = append_directory(directory, logical, physical))
        return e;
    if (auto e = directory_patch(directory, physical, 0, 0, leaf, bytes))
        return e;
    const uint32_t parent = u32(old + 12);
    clear(old, bytes);
    p32(old, directory.number);
    p16(old + 4, 12);
    old[6] = 1;
    old[8] = '.';
    p32(old + 12, parent);
    p16(old + 16, bytes - 12);
    old[18] = 2;
    old[20] = '.';
    old[21] = '.';
    if (volume_.incompat_ & 2)
        old[7] = old[19] = 2;
    old[28] = uint8_t(volume_.default_hash_);
    old[29] = 8;
    p16(old + 32, (bytes - 32 - (volume_.checksums_.enabled ? ext4::index_tail : 0)) / 8);
    p16(old + 34, 1);
    p32(old + 36, logical);
    if (auto e = volume_.map(directory, 0, physical))
        return e;
    if (auto e = directory_patch(directory, physical, 32, 0, old, bytes))
        return e;
    directory.flags |= htree::indexed;
    return 0;
}

long Mutator::index_insert(Inode& directory, htree::Cursor& tree, uint32_t hash, uint32_t block) {
    const unsigned bytes = volume_.block_bytes_;
    const auto levels =
        volume_.incompat_ & ext4::large_dir ? htree::large_levels : htree::classic_levels;
    // Propagate a split up the checked path. Every new right sibling and its
    // parent separator belong to this edit, including a possible new root.
    for (unsigned depth = tree.level + 1; depth--;) {
        auto& index = tree.frame(depth);
        const auto at = tree.positions[depth];
        uint64_t physical;
        if (auto e = volume_.map(directory, tree.location(depth), physical))
            return e;
        if (index.count < index.limit) {
            insert(index.data + index.base, at, hash, block);
            return directory_patch(directory, physical, index.base, 0, index.data, bytes);
        }
        if (!depth && tree.level + 1 == levels)
            return -TU_ENOSPC;
        uint32_t logical;
        uint64_t added;
        if (auto e = append_directory(directory, logical, added))
            return e;
        auto* right = work_->index_new;
        if (!depth) {
            // The shorter internal header leaves three more record slots,
            // enough for the entire old root plus the pending separator.
            internal_node(right, bytes, tree.tail, index.data + 32, index.count);
            insert(right + 8, at, hash, block);
            if (auto e = directory_patch(directory, added, 8, 0, right, bytes))
                return e;
            index.data[30] = tree.level + 1;
            clear(index.data + 34, bytes - 34);
            p16(index.data + 34, 1);
            p32(index.data + 36, logical);
            return directory_patch(directory, physical, 32, 0, index.data, bytes);
        }
        const unsigned cut = index.count / 2;
        const auto split = index.key(cut);
        auto* entries = index.data + 8;
        internal_node(right, bytes, tree.tail, entries + cut * 8, index.count - cut);
        clear(entries + cut * 8, (index.count - cut) * 8);
        p16(entries + 2, cut);
        if (at < cut)
            insert(entries, at, hash, block);
        else
            insert(right + 8, at - cut, hash, block);
        if (auto e = directory_patch(directory, physical, 8, 0, index.data, bytes))
            return e;
        if (auto e = directory_patch(directory, added, 8, 0, right, bytes))
            return e;
        hash = split;
        block = logical;
    }
    return -TU_EIO;
}

long Mutator::indexed_add(Inode& directory, const char* name, unsigned length, const Inode& entry,
                          NameState state) {
    const unsigned bytes = volume_.block_bytes_;
    htree::Cursor tree;
    if (auto e = volume_.index_cursor(directory, tree))
        return e;

    struct Context {
        const Volume* volume;
        const Inode* inode;
    } context{&volume_, &directory};

    tree.io = {&context, [](void* p, uint32_t block, uint8_t* out) {
                   auto& c = *static_cast<Context*>(p);
                   return c.volume->read(*c.inode, uint64_t(block) * c.volume->block_bytes(), out,
                                         c.volume->block_bytes());
               }};
    uint32_t value;
    if (!htree::hash(name, length, volume_.hash_seed_, tree.version, value))
        return -TU_EIO;
    auto* old = work_->index_old;
    Volume::DirectoryMatch match{};
    Volume::Space room;
    if (auto e = volume_.probe(tree, value, name, length, old,
                               state == NameState::check ? &match : nullptr, &room))
        return e;
    if (match.inode)
        return -TU_EEXIST;
    uint64_t physical;
    if (auto e = volume_.map(directory, tree.block(), physical))
        return e;
    uint8_t added[264]{};
    const unsigned needed = (8 + length + 3) & ~3u;
    p32(added, entry.number);
    p16(added + 4, needed);
    p16(added + 6, length);
    if (volume_.incompat_ & 2)
        added[7] = file_type(entry.mode);
    for (unsigned i = 0; i < length; ++i)
        added[8 + i] = uint8_t(name[i]);
    if (room.bytes) {
        if (room.used)
            p16(old + room.offset + 4, room.used);
        auto* target = old + room.offset + room.used;
        copy(target, added, needed);
        p16(target + 4, room.bytes);
        return directory_patch(directory, physical, 0, 0, old, bytes);
    }
    auto* entries = work_->hash_entries;
    unsigned count = 0, total = 0;
    for (unsigned at = 0; at < volume_.leaf_bytes();) {
        const unsigned record = u16(old + at + 4),
                       length = volume_.incompat_ & 2 ? old[at + 6] : u16(old + at + 6);
        if (u32(old + at)) {
            uint32_t hash;
            if (count >= 512 || !htree::hash(reinterpret_cast<char*>(old + at + 8), length,
                                             volume_.hash_seed_, tree.version, hash))
                return -TU_EIO;
            const auto size = (8 + length + 3) & ~3u;
            entries[count++] = {hash, uint16_t(at), uint16_t(size)};
            total += size;
        }
        at += record;
    }
    entries[count++] = {value, UINT16_MAX, uint16_t(needed)};
    total += needed;
    // Heap sort bounds CPU work to O(entries log entries), including deliberate
    // hash collisions. Equal hashes keep a deterministic source-offset order.
    auto less = [](const auto& a, const auto& b) {
        return a.hash < b.hash || (a.hash == b.hash && a.offset < b.offset);
    };
    auto swap = [&](unsigned a, unsigned b) {
        auto t = entries[a];
        entries[a] = entries[b];
        entries[b] = t;
    };
    auto sift = [&](unsigned root, unsigned end) {
        while (root * 2 + 1 < end) {
            unsigned child = root * 2 + 1;
            if (child + 1 < end && less(entries[child], entries[child + 1]))
                ++child;
            if (!less(entries[root], entries[child]))
                break;
            swap(root, child);
            root = child;
        }
    };
    for (unsigned i = count / 2; i > 0; --i)
        sift(i - 1, count);
    for (unsigned i = count; i > 1; --i) {
        swap(0, i - 1);
        sift(0, i - 1);
    }
    unsigned cut = 0, used = 0;
    while (cut + 1 < count && used + entries[cut].size <= total / 2)
        used += entries[cut++].size;
    if (!cut || used > volume_.leaf_bytes() || total - used > volume_.leaf_bytes())
        return -TU_EIO;
    const uint32_t split = entries[cut].hash | (entries[cut - 1].hash == entries[cut].hash);
    uint32_t logical;
    uint64_t new_physical;
    if (auto e = append_directory(directory, logical, new_physical))
        return e;
    auto pack = [&](unsigned begin, unsigned end, uint64_t destination) -> long {
        auto* out = work_->index_new;
        clear(out, bytes);
        unsigned at = 0, last = 0;
        for (unsigned i = begin; i < end; ++i) {
            const auto& item = entries[i];
            const auto* source = item.offset == UINT16_MAX ? added : old + item.offset;
            copy(out + at, source, item.size);
            p16(out + at + 4, item.size);
            last = at;
            at += item.size;
        }
        p16(out + last + 4, volume_.leaf_bytes() - last);
        return directory_patch(directory, destination, 0, 0, out, bytes);
    };
    if (auto e = pack(0, cut, physical))
        return e;
    if (auto e = pack(cut, count, new_physical))
        return e;
    return index_insert(directory, tree, split, logical);
}
}
