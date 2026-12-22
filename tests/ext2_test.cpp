// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <vector>
using namespace kernel;

struct Disk {
    std::vector<uint8_t> data;
    unsigned calls = 0, fail = 0;

    partition::Reader reader() {
        return {this, data.size() / 512, 512, [](void* p, uint64_t off, void* out, size_t n) {
                    auto& d = *static_cast<Disk*>(p);
                    assert(off <= d.data.size() && n <= d.data.size() - off);
                    if (++d.calls == d.fail)
                        return false;
                    memcpy(out, d.data.data() + off, n);
                    return true;
                }};
    }
};

int main(int argc, char** argv) {
    assert(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    assert(input);
    Disk disk{{std::istreambuf_iterator<char>(input), {}}};
    auto work = std::make_unique<ext2::Workspace>();
    ext2::Volume volume;
    auto error = volume.open(disk.reader(), *work);
    if (error) {
        printf("open error %ld\n", error);
        return 1;
    }
    // Filesystem blocks must contain at least one complete hardware sector.
    for (unsigned sector : {1024u, 2048u, 4096u}) {
        auto native = disk.reader();
        native.sector_bytes = sector;
        native.sectors = disk.data.size() / sector;
        auto native_work = std::make_unique<ext2::Workspace>();
        ext2::Volume candidate;
        const auto result = candidate.open(native, *native_work);
        assert(volume.block_bytes() < sector ? result == -TU_ENOTSUP : result == 0);
    }
    ext2::Inode root, hello, hard, payload, sparse, link, acl;
    assert(!volume.inode(2, root));
    // The dot pair shares a block. A failed refill cannot publish bytes,
    // and the second record must not need a second physical read.
    {
        ext2::Volume::DirectoryScan scan(volume, root);
        uint64_t at = 0;
        ext2::Entry item;
        disk.fail = disk.calls + 1;
        assert(scan.next(at, item) == -TU_EIO && !at && !item.inode);
        disk.fail = 0;
        assert(scan.next(at, item) == 1 && !strcmp(item.name, "."));
        const auto calls = disk.calls;
        assert(scan.next(at, item) == 1 && !strcmp(item.name, "..") && disk.calls == calls);
        at = volume.block_bytes() - 1;
        assert(scan.next(at, item) == -TU_EIO);
    }
    assert(!volume.lookup(root, "hello", hello));
    assert(!volume.lookup(root, "hard", hard) && hello.number == hard.number && hello.links == 2);
    assert(hello.uid == 70000 && hello.gid == 80000);
    char bytes[8192]{};
    assert(!volume.read(hello, 0, bytes, hello.size));
    assert(std::string(bytes, hello.size) == "Hello from ext2 on disk!\n");
    assert(!volume.lookup(root, "payload", payload));
    for (uint64_t off = 0; off < payload.size;) {
        auto n = payload.size - off < sizeof(bytes) ? payload.size - off : sizeof(bytes);
        assert(!volume.read(payload, off, bytes, n));
        for (size_t i = 0; i < n; ++i)
            assert(uint8_t(bytes[i]) == uint8_t((off + i) * 13 + (off + i) / 257));
        off += n;
    }
    // The generic backend reports the same mappings as page layouts, but reads
    // indirect/bitmap windows once per admitted run rather than once per pointer.
    for (uint64_t at = 0; at < payload.size;) {
        file_pages::Range run;
        assert(!volume.range(payload, at, 65536, run) && run.valid() && !run.hole);
        const auto bytes = run.bytes < payload.size - at ? run.bytes : payload.size - at;
        for (uint64_t i = 0; i < bytes; ++i)
            assert(disk.data[run.disk + i] == uint8_t((at + i) * 13 + (at + i) / 257));
        at += run.bytes;
    }
    assert(!volume.lookup(root, "sparse", sparse));
    assert(!volume.read(sparse, 0, bytes, sizeof(bytes)));
    for (char b : bytes)
        assert(!b);
    assert(!volume.read(sparse, sparse.size - volume.block_bytes(), bytes, volume.block_bytes()));
    for (unsigned i = 0; i < volume.block_bytes(); ++i)
        assert(!bytes[i]);
    assert(sparse.blocks[14]);
    file_pages::Range range;
    assert(!volume.range(sparse, 0, 65536, range) && range.hole && range.bytes == 65536);
    assert(!volume.range(sparse, sparse.size - volume.block_bytes(), volume.block_bytes(), range) &&
           !range.hole && range.bytes == volume.block_bytes());
    const auto before_ranges = disk.calls;
    assert(!volume.range(payload, 12ull * volume.block_bytes(), 65536, range) && !range.hole);
    assert(range.bytes >= 8 * volume.block_bytes());
    assert(disk.calls - before_ranges < range.bytes / volume.block_bytes());
    for (const auto* name : {"relative", "longlink"}) {
        assert(!volume.lookup(root, name, link));
        assert(!volume.read(link, 0, bytes, link.size));
        assert(link.fast_link == (link.size <= 60));
    }
    assert(!volume.lookup(root, "acl", acl));
    assert(acl.uid == 2000 && acl.gid == 3000 && acl.access.count == 6);
    security::Credentials credentials;
    credentials.user.effective = 1001;
    assert(acl.access.allows(credentials, acl.mode, acl.uid, acl.gid, 4));
    assert(!acl.access.allows(credentials, acl.mode, acl.uid, acl.gid, 2));
    credentials.user.effective = 1002;
    assert(!acl.access.allows(credentials, acl.mode, acl.uid, acl.gid, 4));
    credentials.groups[0] = 3001;
    credentials.group_count = 1;
    assert(acl.access.allows(credentials, acl.mode, acl.uid, acl.gid, 4));

    // Locate real tool-generated metadata so corruptions exercise production
    // range, allocation, xattr and indirect-map validation rather than mocks.
    const auto original = disk.data;
    auto u16 = [&](size_t off) {
        return unsigned(original[off]) | unsigned(original[off + 1]) << 8;
    };
    auto u32 = [&](size_t off) { return u16(off) | uint32_t(u16(off + 2)) << 16; };
    const auto block = volume.block_bytes(), per_group = u32(1064), inode_bytes = u16(1112);
    auto inode_offset = [&](uint32_t number) {
        return uint64_t(work->groups[(number - 1) / per_group].table) * block +
               uint64_t((number - 1) % per_group) * inode_bytes;
    };
    auto put = [&](uint64_t off, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i)
            disk.data[off + i] = value >> (8 * i);
    };
    ext2::Inode rejected;
    put(inode_offset(hello.number) + 40, work->groups[0].table);
    assert(volume.inode(hello.number, rejected) == -TU_EIO);
    disk.data = original;
    put(uint64_t(payload.blocks[12]) * block, payload.blocks[12]);
    assert(volume.read(payload, 12ull * block, bytes, 1) == -TU_EIO);
    assert(volume.range(payload, 12ull * block, 65536, range) == -TU_EIO);
    assert(!volume.range(payload, 0, 65536, range) && range.bytes <= 12 * block);
    // Lookahead failure cannot discard an already authenticated demand prefix.
    disk.data = original;
    put(uint64_t(payload.blocks[12]) * block + 4, payload.blocks[12]);
    assert(!volume.range(payload, 12ull * block, 65536, range) && range.bytes == block);
    assert(volume.range(payload, 13ull * block, 65536, range) == -TU_EIO);
    disk.data = original;
    put(uint64_t(root.blocks[0]) * block + 4, 0);
    uint64_t cursor = 0;
    ext2::Entry entry;
    assert(volume.next(root, cursor, entry) == -TU_EIO);
    assert(volume.lookup(root, "missing", rejected) == -TU_EIO);
    disk.data = original;
    const auto acl_offset = inode_offset(acl.number);
    const auto external = u32(acl_offset + 104);
    auto acl_value = [&](uint64_t header, bool external_block) -> uint64_t {
        const auto first = header + (external_block ? 32 : 4);
        for (auto at = first; u32(at); at += (16 + unsigned(original[at]) + 3) & ~3u)
            if (original[at + 1] == 2)
                return (external_block ? header : first) + u16(at + 2);
        return 0;
    };
    uint64_t value = 0;
    if (inode_bytes > 128)
        value = acl_value(acl_offset + 128 + u16(acl_offset + 128), false);
    if (!value && external)
        value = acl_value(uint64_t(external) * block, true);
    assert(value);
    put(value, 99);
    assert(volume.inode(acl.number, rejected) == -TU_ENOTSUP);
    disk.data = original;
    disk.data[acl_offset] ^= 1; // ACL OTHER permissions must agree with inode mode.
    assert(volume.inode(acl.number, rejected) == -TU_EIO);
    disk.data = original;
    cursor = 0;
    while (true) {
        const auto start = cursor;
        auto result = volume.next(root, cursor, entry);
        assert(result >= 0);
        if (!result)
            break;
        if (!strcmp(entry.name, "empty")) {
            memcpy(disk.data.data() + uint64_t(root.blocks[0]) * block + start + 8, "hello", 5);
            break;
        }
    }
    assert(volume.lookup(root, "hello", rejected) == -TU_EIO);
    disk.data = original;

    for (unsigned off : {1024u + 56, 1024u + 58, 1024u + 96, 1024u + 100, 1024u + 24}) {
        disk.data = original;
        disk.data[off] ^= 0x80;
        ext2::Volume bad;
        assert(bad.open(disk.reader(), *work) < 0);
    }
    disk.data = original;
    // Restore workspace overwritten by failed open attempts.
    ext2::Volume restored;
    assert(!restored.open(disk.reader(), *work));
    disk.fail = disk.calls + 1;
    assert(restored.read(hello, 0, bytes, 1) == -TU_EIO);
    puts(
        "PASS: ext2 standard images, indirect/sparse reads, links, ACLs and malformed superblocks");
}
