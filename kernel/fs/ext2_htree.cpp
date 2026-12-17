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

// Adapted traversal and collision ordering; Tunix performs strict format validation.
#include <kernel/ext2_htree.hpp>
#include <tunix/abi.h>
#include <new>
#if __STDC_HOSTED__
#include <cstdlib>
#else
#include <kernel/heap.hpp>
#endif

namespace kernel::ext2::htree {
long Index::check(unsigned bytes, uint32_t blocks, bool root, uint32_t floor, unsigned tail_bytes) {
    base = root ? 32 : 8;
    lower = floor;
    if (bytes < 1024 || bytes > 4096 || (bytes & (bytes - 1)))
        return -TU_EIO;
    if (!root && (u32(data) || u16(data + 4) != bytes || u16(data + 6)))
        return -TU_EIO;
    count = u16(data + base + 2);
    limit = u16(data + base);
    if (!count || count > limit || limit != (bytes - base - tail_bytes) / 8)
        return -TU_EIO;
    for (unsigned i = 0; i < count; ++i)
        if (!block(i) || block(i) >= blocks || block(i) >= max_blocks || (i && key(i) < key(i - 1)))
            return -TU_EIO;
    return 0;
}

unsigned Index::seek(uint32_t hash) const {
    unsigned lo = 0, hi = count;
    while (lo + 1 < hi) {
        unsigned mid = (lo + hi) / 2;
        if (key(mid) <= hash)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

static void free_path(Index* nodes) {
#if __STDC_HOSTED__
    std::free(nodes);
#else
    memory::deallocate(nodes);
#endif
}

Cursor::~Cursor() {
    free_path(nodes_);
}

long Cursor::open(Reader reader, unsigned block_bytes, unsigned count, uint32_t inode,
                  bool unsigned_hash, unsigned tail_bytes, bool large) {
    tail = tail_bytes;
    io = reader;
    bytes = block_bytes;
    blocks = count;
    if (!io.read || !blocks || bytes < 1024 || bytes > sizeof(root.data) || (bytes & (bytes - 1)) ||
        tail > bytes - 40)
        return -TU_EIO;
    if (auto e = io.read(io.context, 0, root.data))
        return e;
    const auto* p = root.data;
    if (u32(p) != inode || u16(p + 4) != 12 || p[6] != 1 || (p[7] && p[7] != 2) || p[8] != '.' ||
        !u32(p + 12) || u16(p + 16) != bytes - 12 || p[18] != 2 || (p[19] && p[19] != 2) ||
        p[20] != '.' || p[21] != '.' || u32(p + 24) || p[29] != 8 ||
        p[30] >= (large ? large_levels : classic_levels) || p[31])
        return -TU_EIO;
    version = p[28];
    level = p[30];
    if (version > 5)
        return -TU_ENOTSUP;
    if (unsigned_hash && version <= 2)
        version += 3;
    if (auto e = root.check(bytes, blocks, true, 0, tail))
        return e;
    if (allocated_ < level) {
#if __STDC_HOSTED__
        auto* storage = std::malloc(sizeof(Index) * level);
#else
        auto* storage = memory::allocate(sizeof(Index) * level, alignof(Index));
#endif
        if (!storage)
            return -TU_ENOMEM;
        free_path(nodes_);
        nodes_ = static_cast<Index*>(storage);
        for (unsigned i = 0; i < level; ++i)
            new (&nodes_[i]) Index;
        allocated_ = level;
    }
    return 0;
}

long Cursor::descend(unsigned from, const uint32_t* target) {
    for (unsigned depth = from + 1; depth <= level; ++depth) {
        const auto& parent = frame(depth - 1);
        auto& child = frame(depth);
        if (auto e = io.read(io.context, location(depth), child.data))
            return e;
        if (auto e = child.check(bytes, blocks, false, parent.key(positions[depth - 1]), tail))
            return e;
        // A rightmost child inherits the next separator from its ancestors.
        for (unsigned up = depth; up--;) {
            if (positions[up] + 1 < frame(up).count) {
                if (child.key(child.count - 1) > frame(up).key(positions[up] + 1))
                    return -TU_EIO;
                break;
            }
        }
        positions[depth] = target ? child.seek(*target) : 0;
    }
    return 0;
}

long Cursor::first() {
    positions[0] = 0;
    return descend(0, nullptr);
}

long Cursor::seek(uint32_t hash) {
    positions[0] = root.seek(hash);
    return descend(0, &hash);
}

bool Cursor::continues(uint32_t hash) const {
    for (unsigned depth = level + 1; depth--;) {
        const auto& index = frame(depth);
        if (positions[depth] + 1 < index.count)
            return (index.key(positions[depth] + 1) & ~1u) == hash;
    }
    return false;
}

long Cursor::next() {
    for (unsigned depth = level + 1; depth--;) {
        if (positions[depth] + 1 == frame(depth).count)
            continue;
        ++positions[depth];
        if (auto e = descend(depth, nullptr))
            return e;
        return 1;
    }
    return 0;
}
}
