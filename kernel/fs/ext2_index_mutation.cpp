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

void node_header(uint8_t* p, unsigned bytes, unsigned count) {
    clear(p, bytes);
    p16(p + 4, bytes);
    p16(p + 8, (bytes - 8) / 8);
    p16(p + 10, count);
}

void insert(htree::Index& index, unsigned after, uint32_t hash, uint32_t block) {
    for (unsigned i = index.count; i > after + 1; --i)
        copy(index.data + index.base + i * 8, index.data + index.base + (i - 1) * 8, 8);
    p32(index.data + index.base + (after + 1) * 8, hash);
    p32(index.data + index.base + (after + 1) * 8 + 4, block);
    p16(index.data + index.base + 2, ++index.count);
}
}

long Mutator::append_directory(Inode& directory, uint32_t& logical, uint32_t& physical) {
    if (directory.size >= directory_limit)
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
    for (unsigned at = 12; at < bytes;) {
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
    p16(leaf + last + 4, bytes - last);
    uint32_t logical, physical;
    if (auto e = append_directory(directory, logical, physical))
        return e;
    if (auto e = patch(uint64_t(physical) * bytes, leaf, bytes))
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
    p16(old + 32, (bytes - 32) / 8);
    p16(old + 34, 1);
    p32(old + 36, logical);
    if (auto e = volume_.map(directory, 0, physical))
        return e;
    if (auto e = patch(uint64_t(physical) * bytes, old, bytes))
        return e;
    directory.flags |= htree::indexed;
    return 0;
}

long Mutator::index_insert(Inode& directory, htree::Cursor& tree, uint32_t hash, uint32_t block) {
    const unsigned bytes = volume_.block_bytes_;
    auto write_index = [&](uint32_t logical, const htree::Index& index) -> long {
        uint32_t physical;
        if (auto e = volume_.map(directory, logical, physical))
            return e;
        return patch(uint64_t(physical) * bytes, index.data, bytes);
    };
    if (!tree.level && tree.root.count < tree.root.limit) {
        insert(tree.root, tree.r, hash, block);
        return write_index(0, tree.root);
    }
    if (!tree.level) {
        // Promote the full root to an internal node; a classic node has three
        // more entry slots than the root, so the pending insertion fits.
        uint32_t logical, physical;
        if (auto e = append_directory(directory, logical, physical))
            return e;
        node_header(tree.node.data, bytes, tree.root.count);
        copy(tree.node.data + 8, tree.root.data + 32, tree.root.count * 8);
        p16(tree.node.data + 8, (bytes - 8) / 8);
        if (auto e = tree.node.check(bytes, unsigned(directory.size / bytes), false))
            return e;
        tree.n = tree.r;
        tree.r = 0;
        tree.level = 1;
        tree.root.data[30] = 1;
        p16(tree.root.data + 34, 1);
        p32(tree.root.data + 36, logical);
        tree.root.count = 1;
        if (auto e = write_index(0, tree.root))
            return e;
        if (auto e = patch(uint64_t(physical) * bytes, tree.node.data, bytes))
            return e;
    }
    if (tree.node.count == tree.node.limit) {
        if (tree.root.count == tree.root.limit)
            return -TU_ENOSPC;
        const auto old_block = tree.root.block(tree.r);
        const unsigned cut = tree.node.count / 2, right_count = tree.node.count - cut;
        const uint32_t split = tree.node.key(cut);
        uint32_t logical, physical;
        if (auto e = append_directory(directory, logical, physical))
            return e;
        auto* right = work_->index_new;
        node_header(right, bytes, right_count);
        copy(right + 8, tree.node.data + 8 + cut * 8, right_count * 8);
        p16(right + 8, (bytes - 8) / 8);
        p16(right + 10, right_count);
        tree.node.count = cut;
        p16(tree.node.data + 10, cut);
        if (auto e = write_index(old_block, tree.node))
            return e;
        if (auto e = patch(uint64_t(physical) * bytes, right, bytes))
            return e;
        insert(tree.root, tree.r, split, logical);
        if (auto e = write_index(0, tree.root))
            return e;
        if (tree.n >= cut) {
            copy(tree.node.data, right, bytes);
            tree.n -= cut;
            ++tree.r;
            if (auto e = tree.node.check(bytes, unsigned(directory.size / bytes), false, split))
                return e;
        }
    }
    insert(tree.node, tree.n, hash, block);
    return write_index(tree.root.block(tree.r), tree.node);
}

long Mutator::indexed_add(Inode& directory, const char* name, const Inode& entry) {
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
    unsigned length = 0;
    while (name[length])
        ++length;
    uint32_t value;
    if (!htree::hash(name, length, volume_.hash_seed_, tree.version, value))
        return -TU_EIO;
    if (auto e = tree.seek(value))
        return e;
    const auto target = tree.block();
    uint32_t physical;
    if (auto e = volume_.map(directory, target, physical))
        return e;
    auto* old = work_->index_old;
    if (auto e = tree.io.read(tree.io.context, target, old))
        return e;
    uint8_t added[264]{};
    const unsigned needed = (8 + length + 3) & ~3u;
    p32(added, entry.number);
    p16(added + 4, needed);
    p16(added + 6, length);
    if (volume_.incompat_ & 2)
        added[7] = (entry.mode & TU_S_IFMT) == TU_S_IFREG   ? 1
                   : (entry.mode & TU_S_IFMT) == TU_S_IFDIR ? 2
                                                            : 7;
    for (unsigned i = 0; i < length; ++i)
        added[8 + i] = uint8_t(name[i]);
    for (unsigned at = 0; at < bytes;) {
        const unsigned record = u16(old + at + 4),
                       size = volume_.incompat_ & 2 ? old[at + 6] : u16(old + at + 6);
        const unsigned used = u32(old + at) ? (8 + size + 3) & ~3u : 0;
        if (record - used >= needed) {
            if (used)
                p16(old + at + 4, used);
            copy(old + at + used, added, needed);
            p16(old + at + used + 4, record - used);
            return patch(uint64_t(physical) * bytes, old, bytes);
        }
        at += record;
    }
    auto* entries = work_->hash_entries;
    unsigned count = 0, total = 0;
    for (unsigned at = 0; at < bytes;) {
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
    if (!cut || used > bytes || total - used > bytes)
        return -TU_EIO;
    const uint32_t split = entries[cut].hash | (entries[cut - 1].hash == entries[cut].hash);
    uint32_t logical, new_physical;
    if (auto e = append_directory(directory, logical, new_physical))
        return e;
    auto pack = [&](unsigned begin, unsigned end, uint32_t destination) -> long {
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
        p16(out + last + 4, bytes - last);
        return patch(uint64_t(destination) * bytes, out, bytes);
    };
    if (auto e = pack(0, cut, physical))
        return e;
    if (auto e = pack(cut, count, new_physical))
        return e;
    return index_insert(directory, tree, split, logical);
}
}
