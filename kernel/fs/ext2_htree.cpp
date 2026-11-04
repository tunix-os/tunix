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

namespace kernel::ext2::htree {
long Index::check(unsigned bytes, uint32_t blocks, bool root, uint32_t floor) {
    base = root ? 32 : 8;
    lower = floor;
    if (bytes < 1024 || bytes > 4096 || (bytes & (bytes - 1)))
        return -TU_EIO;
    if (!root && (u32(data) || u16(data + 4) != bytes || u16(data + 6)))
        return -TU_EIO;
    count = u16(data + base + 2);
    limit = u16(data + base);
    if (!count || count > limit || limit != (bytes - base) / 8)
        return -TU_EIO;
    for (unsigned i = 0; i < count; ++i)
        if (!block(i) || block(i) >= blocks || (i && key(i) < key(i - 1)))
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

long Cursor::open(Reader reader, unsigned block_bytes, unsigned count, uint32_t inode,
                  bool unsigned_hash) {
    io = reader;
    bytes = block_bytes;
    blocks = count;
    if (!io.read || !blocks)
        return -TU_EIO;
    if (auto e = io.read(io.context, 0, root.data))
        return e;
    const auto* p = root.data;
    if (u32(p) != inode || u16(p + 4) != 12 || p[6] != 1 || (p[7] && p[7] != 2) || p[8] != '.' ||
        !u32(p + 12) || u16(p + 16) != bytes - 12 || p[18] != 2 || (p[19] && p[19] != 2) ||
        p[20] != '.' || p[21] != '.' || u32(p + 24) || p[29] != 8 || p[30] > 1 || p[31])
        return -TU_EIO;
    version = p[28];
    level = p[30];
    if (version > 5)
        return -TU_ENOTSUP;
    if (unsigned_hash && version <= 2)
        version += 3;
    return root.check(bytes, blocks, true);
}

long Cursor::load() {
    n = 0;
    if (!level)
        return 0;
    if (auto e = io.read(io.context, root.block(r), node.data))
        return e;
    if (auto e = node.check(bytes, blocks, false, root.key(r)))
        return e;
    if (r + 1 < root.count && node.key(node.count - 1) > root.key(r + 1))
        return -TU_EIO;
    return 0;
}

long Cursor::first() {
    r = 0;
    return load();
}

long Cursor::seek(uint32_t hash) {
    r = root.seek(hash);
    if (auto e = load())
        return e;
    if (level)
        n = node.seek(hash);
    return 0;
}

long Cursor::next() {
    if (level && ++n < node.count)
        return 1;
    if (++r == root.count)
        return 0;
    if (auto e = load())
        return e;
    return 1;
}
}
