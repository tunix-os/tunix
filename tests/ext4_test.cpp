// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>
#include "ext4_disk.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
using namespace kernel;
using namespace kernel::ext2;

// Exercise structural validation independently of checksum failures.
static void admission(Disk& disk, const Volume& fs, Workspace& work) {
    using namespace htree;
    auto* s = disk.data + 1024;
    const auto size = fs.block_bytes();
    const auto inode_bytes = u16(s + 88);
    ext4::Checksums sums;
    sums.enabled = u32(s + 100) & ext4::metadata_csum;
    sums.descriptor_bytes = u32(s + 96) & ext4::wide ? 64 : 32;
    sums.seed = u32(s + 96) & ext4::csum_seed ? u32(s + 624) : ext4::crc(~0u, s + 104, 16);
    if (!sums.enabled && (u32(s + 100) & ext4::gdt_csum))
        sums.enable_legacy(s + 104);

    auto scratch = std::make_unique<MutationWorkspace>();
    auto refused = [&](uint8_t* bytes, unsigned length, auto change) {
        uint8_t saved[4096];
        memcpy(saved, bytes, length);
        change(bytes);
        Mutator writer;
        Workspace tmp;
        const auto before = disk.attempts;
        assert(writer.open(disk.writer(), tmp, *scratch, Format::ext4) < 0);
        assert(disk.attempts == before && !disk.poisoned);
        memcpy(bytes, saved, length);
    };
    auto seal_super = [&]() {
        if (sums.enabled)
            p32(s + 1020, ext4::crc(~0u, s, 1020));
    };
    auto field = [&](unsigned off, uint32_t value) {
        refused(s, 1024, [&](auto* raw) {
            p32(raw + off, value);
            seal_super();
        });
    };
    field(0, u32(s) - 1); // truncated final inode group
    field(84, 2);
    field(96, u32(s + 96) | 0x80000000u);
    field(100, u32(s + 100) | 0x200); // bigalloc
    if (fs.journaled()) {
        field(224, 7);
        field(228, 1);
        refused(s, 1024, [&](uint8_t* raw) {
            // A replay request must not bypass guarded-boot geometry checks.
            p32(raw + 96, u32(raw + 96) | ext4::recover);
            const auto format = format_hint(u32(raw + 96));
            assert(format == Format::ext4);
            auto probe = [&]() {
                Volume candidate;
                Workspace probe_work;
                seal_super();
                return candidate.open(disk.reader(), probe_work, true, format);
            };
            assert(probe() == -TU_ENOTRECOVERABLE);
            p32(raw + 32, 0); // blocks per group
            assert(probe() == -TU_EINVAL);
        });
    }
    if (work.orphans.count)
        field(640, u32(s + 224)); // aliased system file

    auto* desc = disk.data + (size == 1024 ? 2 : 1) * size;
    auto descriptor = [&](unsigned group, auto change) {
        refused(desc + group * sums.descriptor_bytes, sums.descriptor_bytes, [&](auto* raw) {
            change(raw);
            if (sums.groups())
                p16(raw + 30, sums.descriptor(group, raw));
        });
    };
    descriptor(0, [](auto* d) { p16(d + 12, UINT16_MAX); });
    descriptor(0, [](auto* d) { p16(d + 16, UINT16_MAX); });
    descriptor(0, [](auto* d) { p32(d + 4, u32(d)); });
    if (fs.inodes() > u32(s + 40))
        descriptor(1, [&](auto* d) { p32(d + 8, u32(desc + 8)); });

    auto* root = disk.data + work.groups[0].table * size + inode_bytes;
    auto extent = [&](unsigned off, unsigned value) {
        refused(root, inode_bytes, [&](auto* raw) {
            p16(raw + 40 + off, value);
            sums.seal_inode(2, raw, inode_bytes);
        });
    };
    extent(2, 5); // an inode root holds four entries
    extent(4, UINT16_MAX);
    extent(6, ext4::max_depth + 1);
    if (!fs.journaled())
        return;

    auto* header = disk.data + work.journal_map.find(0)->owner * size;
    auto bad_header = [&](unsigned off, uint32_t value) {
        refused(header, size, [&](auto* raw) {
            p32(raw + 40, __builtin_bswap32(16)); // JBD2_CSUM_V3
            raw[80] = 4;
            p32(raw + off, __builtin_bswap32(value));
            p32(raw + 252, 0);
            p32(raw + 252, __builtin_bswap32(ext4::crc(~0u, raw, 1024)));
        });
    };
    bad_header(12, 512);
    bad_header(16, UINT32_MAX);
    bad_header(20, 0);
    bad_header(28, 1);
    bad_header(36, 1); // contradictory v1 and v3
    bad_header(40, 8 | 16);
    bad_header(40, 0x80000000);
    bad_header(64, 2);
    if (fs.fast_commit())
        bad_header(84, UINT32_MAX);

    // Simulate an internal journal added after formatting. Inline extents
    // allow moving its inode record without refingerprinting external nodes.
    uint64_t pos;
    size_t n;
    assert(!fs.inode_storage(8, pos, n) && n == inode_bytes);
    auto* journal = disk.data + pos;
    if (!u16(journal + 46)) {
        Inode parent, target;
        assert(!fs.inode(2, parent) && !fs.lookup(parent, "hello", target));
        assert(!fs.inode_storage(target.number, pos, n));
        uint8_t saved[4096];
        auto* copy = disk.data + pos;
        memcpy(saved, copy, n);
        memcpy(copy, journal, n);
        sums.seal_inode(target.number, copy, n);
        p32(s + 224, target.number);
        seal_super();
        Workspace temp;
        Volume moved;
        assert(!moved.open(disk.reader(), temp, false, Format::ext4));
        assert(moved.inode(target.number, target) == -TU_EIO);
        memcpy(copy, saved, n);
        p32(s + 224, 8);
        seal_super();
    }
    puts("PASS: inconsistent checksummed ext4 metadata refused before first write");
}

static void reads(Disk& disk) {
    Workspace work;
    Volume fs;
    assert(fs.open(disk.reader(), work) == -TU_ENOTSUP);
    const long result = fs.open(disk.reader(), work, false, Format::ext4);
    if (result)
        fprintf(stderr, "volume open failed: %ld\n", result);
    assert(!result);
    Inode root, node;
    assert(!fs.inode(2, root));
    assert(fs.inode(8, node) < 0);
    assert(root.flags & ext4::extent_inode);
    assert(root.flags & htree::indexed);
    assert(!fs.lookup(root, "hello", node));
    assert(node.uid == 70000 && node.gid == 80000 && node.links == 2);
    assert(!fs.lookup(root, "acl", node) && node.access.count);
    assert(!fs.lookup(root, "sub", node) && node.defaults.count);
    assert(!fs.lookup(root, "longlink", node) && !node.fast_link);
    assert(!fs.lookup(root, "relative", node) && node.fast_link);
    // Cross HTree nodes and checksum tails in one lease. Compare every
    // record to a fresh reader resuming from its physical byte cookie.
    uint64_t offset = 0, resumed = 0;
    Entry ent, other;
    unsigned names = 0;
    {
        Volume::DirectoryScan scan(fs, root);
        disk.watch_first = disk.watch_reads = 0;
        disk.watch_end = disk.size;
        uint64_t reads = 0;
        for (;;) {
            const auto before = disk.watch_reads;
            const auto count = scan.next(offset, ent);
            reads += disk.watch_reads - before;
            assert(count >= 0 && fs.next(root, resumed, other) == count && offset == resumed);
            if (!count)
                break;
            assert(ent.inode == other.inode && ent.type == other.type && ent.next == other.next &&
                   !strcmp(ent.name, other.name));
            ++names;
        }
        assert(offset == root.size && names > 64 && reads < names);
        disk.watch_end = disk.watch_reads = 0;
    }
    admission(disk, fs, work);
    const auto block = fs.block_bytes();
    uint8_t bytes[65536];
    for (const auto* name : {"sparse", "fragment", "payload"}) {
        assert(!fs.lookup(root, name, node));
        if (!strcmp(name, "fragment"))
            assert(htree::u16(reinterpret_cast<uint8_t*>(node.blocks) + 6) == 1);
        const auto end = !strcmp(name, "sparse") ? block : node.size;
        for (uint64_t pos = 0; pos < end;) {
            const auto n = std::min<uint64_t>(end - pos, sizeof(bytes));
            assert(!fs.read(node, pos, bytes, n));
            for (unsigned i = 0; i < n; ++i)
                assert(bytes[i] ==
                       (!strcmp(name, "payload") ? uint8_t((pos + i) * 13 + (pos + i) / 257) : 0));
            pos += n;
        }
        file_pages::Range run;
        assert(!fs.range(node, 0, 65536, run) && run.valid());
        assert(run.hole == bool(strcmp(name, "payload")));
    }
    assert(!fs.lookup(root, "sparse", node));
    assert(!fs.read(node, node.size - block, bytes, block));
    for (unsigned i = 0; i < block; ++i)
        assert(!bytes[i]);

    if (htree::u32(disk.data + 1124) & ext4::metadata_csum) {
        auto corrupt = [&](size_t at) {
            disk.data[at] ^= 1;
            Volume invalid;
            Workspace tmp;
            assert(invalid.open(disk.reader(), tmp, false, Format::ext4) < 0);
            disk.data[at] ^= 1;
        };
        corrupt(1024 + 120);
        if (work.orphans.count) {
            const auto where = work.orphans.blocks[0].physical * block;
            corrupt(where);
            corrupt(where + block - 1);
        }
        corrupt((block == 1024 ? 2 : 1) * block + 16);
        corrupt(work.groups[0].block_bitmap * block + 52);
        corrupt(work.groups[0].inode_bitmap * block + htree::u32(disk.data + 1024 + 40) / 8 - 1);
        corrupt(work.groups[0].table * block + htree::u16(disk.data + 1024 + 88) + 12);
        file_pages::Layout layout;
        assert(!fs.layout(root, 0, layout));
        auto* tail = disk.data + layout.extents[0].disk + block - 1;
        *tail ^= 1;
        assert(fs.lookup(root, "hello", node) == -TU_EIO);
        *tail ^= 1;
        assert(!fs.lookup(root, "fragment", node));
        auto* extent = disk.data + uint64_t(node.blocks[4]) * block;
        extent[300] ^= 1;
        assert(fs.read(node, 0, bytes, 1) == -TU_EIO);
        extent[300] ^= 1;
    }
    printf("PASS: ext4 geometry, checksums, ACLs, indexed lookup, holes and extents (%u)\n", block);
}

static void check(long value, const char* what) {
    if (value < 0) {
        fprintf(stderr, "%s failed: %ld\n", what, value);
        abort();
    }
}

static void attributes(Mutator& writer, Inode& file) {
    auto& volume = writer.volume();
    uint8_t bytes[4096]{};
    const auto now = 1797000000;
    auto query = [&](unsigned flags, const char* key, uint8_t* value, unsigned size) {
        vfs::UserAttribute a{flags, reinterpret_cast<const uint8_t*>(key),
                             key ? unsigned(strlen(key)) : 0, value, size};
        return a.changes() ? writer.user_attribute(file, a, now) : volume.user_attribute(file, a);
    };
    const unsigned create = TU_XATTR_SET | TU_XATTR_CREATE;
    const unsigned replace = TU_XATTR_SET | TU_XATTR_REPLACE;
    assert(query(TU_XATTR_LIST, nullptr, nullptr, 0) == sizeof("user.host") + sizeof("user.keep"));
    assert(query(TU_XATTR_GET, "host", bytes, 6) == 6 && !memcmp(bytes, "origin", 6));
    assert(query(create, "host", nullptr, 0) == -TU_EEXIST);
    assert(query(replace, "absent", nullptr, 0) == -TU_ENODATA);
    assert(!query(create, "binary", nullptr, 0));
    assert(!query(TU_XATTR_GET, "binary", nullptr, 0));
    const auto block = volume.block_bytes();
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(i % 251);
    assert(!query(replace, "binary", bytes, 502));
    assert(query(replace, "binary", bytes, block) == -TU_ENOSPC);
    assert(query(TU_XATTR_GET, "binary", bytes, 501) == -TU_ERANGE);
    assert(query(TU_XATTR_GET, "binary", bytes, sizeof(bytes)) == 502);
    for (unsigned i = 0; i < 502; ++i)
        assert(bytes[i] == i % 251);
    assert(!query(create, "extra", bytes, 11));
    assert(!query(TU_XATTR_REMOVE, "extra", nullptr, 0));
    assert(query(TU_XATTR_REMOVE, "extra", nullptr, 0) == -TU_ENODATA);
    assert(file.access.count && file.access.matches_mode(file.mode));
}

static void writes(Disk& disk) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    auto* super = disk.data + 1024;
    const auto mounts = htree::u16(super + 52);
    // A Linux replay can leave stale summaries. Allocation must use the
    // checked group descriptors and restore the totals on the first write.
    const auto blocks = htree::u32(super + 12), inodes = htree::u32(super + 16);
    assert(blocks && inodes);
    htree::p32(super + 12, 0);
    htree::p32(super + 16, 0);
    if (htree::u32(super + 100) & ext4::metadata_csum)
        htree::p32(super + 1020, ext4::crc(~0u, super, 1020));
    ext4::JournalOptions opts;
    opts.wall_seconds = []() -> uint64_t { return 1700000000; };
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, opts), "open");
    assert(htree::u16(super + 52) == mounts + 1);
    assert(htree::u32(super + 12) == blocks && htree::u32(super + 16) == inodes);
    assert(htree::u32(super + 44) == opts.wall_seconds() && !super[0x275]);
    const auto bytes = fs.block_bytes();
    Inode root, file, dir, other, victim;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    for (auto name : {"program", "records", "empty"}) {
        check(fs.lookup(root, name, file), "imported privilege");
        assert(file.file_capability);
        if (!strcmp(name, "program"))
            check(writer.write(file, 0, "x", 1, now), "overwrite privilege");
        else if (!strcmp(name, "records"))
            check(writer.truncate(file, 47, now), "truncate privilege");
        else
            check(writer.reserve(file, 0, bytes, now, 4), "allocate privilege");
        assert(!file.file_capability && !(file.mode & 06000u));
    }
    check(writer.create(root, "testdir", TU_S_IFDIR | 0755, 1000, 1001, now, dir), "mkdir");
    check(writer.create(root, "testdir2", TU_S_IFDIR | 0755, 1000, 1001, now, other), "mkdir");
    const bool logged = fs.journaled();
    auto committed = writer.journal_stats().commits;
    if (work.placement.active())
        assert(work.placement.index(writer.inode_group(dir.number)) !=
               work.placement.index(writer.inode_group(other.number)));
    // The last namespace edit can free a blockless file. Hard links or
    // allocated data always retain the ordinary owner obligations.
    bool retired = false;
    check(writer.create(dir, "gone", TU_S_IFREG | 0600, 0, 0, now, file), "blockless file");
    check(writer.link(dir, "other", file, now), "second name");
    check(writer.unlink(dir, "other", file, false, now, &retired), "keep inode");
    assert(!retired && file.links == 1);
    check(writer.unlink(dir, "gone", file, false, now, &retired), "last blockless link");
    assert(retired == logged && !file.links);
    const auto number = file.number, generation = file.generation;
    if (!retired)
        check(writer.drop(file, now), "drop empty");
    check(writer.create(dir, "gone", TU_S_IFREG | 0600, 0, 0, now, file), "reuse");
    assert(file.number == number && file.generation == generation + 1);
    check(writer.write(file, 0, "x", 1, now), "allocate");
    check(writer.unlink(dir, "gone", file, false, now, &retired), "last allocated link");
    assert(!retired && !file.links);
    check(writer.drop(file, now), "drop allocated");
    check(writer.file_flags(dir, TU_FS_DIRSYNC_FL | TU_FS_TOPDIR_FL, now),
          "set dirsync and topdir");
    check(writer.create(dir, "nested", TU_S_IFDIR | 0755, 1000, 1001, now, file), "mkdir nested");
    assert(file.directory_sync() && !file.synchronous() && !(file.flags & TU_FS_TOPDIR_FL));
    assert(!logged || writer.journal_stats().commits > committed);
    committed = writer.journal_stats().commits;
    check(writer.rename(dir, "nested", other, "moved", file, victim, now), "rename directory");
    assert(!logged || writer.journal_stats().commits > committed);
    check(writer.file_flags(dir, 0, now), "clear dirsync");
    check(fs.lookup(file, "..", victim), "verify dotdot");
    assert(victim.number == other.number);
    check(writer.create(dir, "file", TU_S_IFREG | 0644, 1000, 1001, now, file), "create");
    assert(writer.file_flags(file, TU_FS_TOPDIR_FL, now) == -TU_EINVAL);
    uint8_t contents[65536], readback[65536];
    for (unsigned i = 0; i < sizeof(contents); ++i)
        contents[i] = uint8_t(i + 7);
    for (unsigned i = 0; i < 1024; ++i) {
        const auto logical = i % 2 ? 1024 - (i + 1) / 2 : i / 2;
        check(writer.write(file, uint64_t(logical) * bytes * 2, contents, bytes, now), "fragment");
    }
    for (unsigned i = 0; i < 1024; ++i) {
        check(fs.read(file, uint64_t(i) * bytes * 2, readback, bytes), "read extent");
        assert(!memcmp(contents, readback, bytes));
    }
    for (unsigned i = 0; i < 1023; ++i) {
        const auto offset = long(i) * bytes * 2;
        assert(fs.seek_range(file, offset + 1, true) == offset + 1);
        assert(fs.seek_range(file, offset + 1, false) == offset + bytes);
        assert(fs.seek_range(file, offset + bytes, true) == offset + 2 * bytes);
    }
    // Validate the reporting cursor against 1024 separately allocated
    // extents, including index blocks outside the inode.
    vfs::FileExtents report{0, UINT64_MAX, false};
    unsigned runs = 0;
    do {
        report.count = 0;
        check(fs.file_extents(file, report), "extent walk");
        for (unsigned i = 0; i < report.count; ++i) {
            const auto& record = report.results[i];
            assert(record.fe_logical == 2 * runs * bytes && record.fe_length == bytes);
            assert(record.fe_physical &&
                   record.fe_flags == (runs == 1023 ? TU_FIEMAP_EXTENT_LAST : 0));
            ++runs;
        }
    } while (!report.complete);
    assert(runs == 1024);
    assert(fs.seek_range(file, file.size - 1, false) == long(file.size));
    assert(fs.seek_range(file, file.size, false) == -TU_ENXIO);
    // Remove whole leaves and update the lower bounds of the survivors.
    // The first/last partial blocks must keep their unmodified sides.
    constexpr unsigned punch = TU_FALLOC_FL_PUNCH_HOLE | TU_FALLOC_FL_KEEP_SIZE;
    auto sectors = file.sectors;
    const uint64_t begin = 144 * bytes + 13, end = 1942 * bytes + 41;
    for (auto at = begin; at < end;) {
        const auto next = ((at / bytes) + 32) * bytes;
        const auto count = (next < end ? next : end) - at;
        check(writer.reserve(file, at, count, now, 64, punch), "punch tree");
        at += count;
    }
    assert(file.sectors <= sectors - 898 * (bytes / 512));
    assert(fs.seek_range(file, begin, false) == long(145 * bytes));
    assert(fs.seek_range(file, begin + bytes, true) == long(1942 * bytes));
    check(fs.read(file, 144 * bytes, readback, bytes), "punch left");
    for (unsigned i = 0; i < bytes; ++i)
        assert(readback[i] == (i < 13 ? contents[i] : 0));
    check(fs.read(file, 1942 * bytes, readback, bytes), "punch right");
    for (unsigned i = 0; i < bytes; ++i)
        assert(readback[i] == (i < 41 ? 0 : contents[i]));
    check(writer.sync(), "commit punched tree");
    check(writer.truncate(file, 39 * bytes + 19, now, 17), "shrink");
    check(writer.link(other, "linked", file, now), "link");
    check(writer.unlink(dir, "file", file, false, now), "unlink");
    check(fs.lookup(root, "fragment", file), "unwritten");
    assert(fs.seek_range(file, 0, true) == -TU_ENXIO);
    assert(fs.seek_range(file, 12, false) == 12);
    check(writer.write(file, 5, contents, 50, now), "unwritten conversion");
    assert(fs.seek_range(file, 0, true) == 0 && fs.seek_range(file, 5, false) == long(bytes));
    check(fs.read(file, 0, readback, bytes), "converted read");
    for (unsigned i = 0; i < bytes; ++i)
        assert(readback[i] == (i >= 5 && i < 55 ? contents[i - 5] : 0));
    check(fs.lookup(root, "acl", file), "acl file");
    attributes(writer, file);
    assert(file.file_capability);
    check(writer.metadata(file, TU_S_IFREG | 0640, 2000, 3000, now, now, now), "setattr");
    assert(file.file_capability); // chmod alone does not strip a Linux capability.
    check(writer.metadata(file, file.mode, 2000, 3000, now, now, now, true), "same-ID chown");
    assert(!file.file_capability);
    check(fs.lookup(root, "acl", file), "acl reload");
    // Reserve much more than fits in transaction scratch. The sectors
    // remain uninitialized, even after explicitly putting nonzero old
    // contents under them. Only the modified subrange may become readable.
    check(writer.create(other, "reserved", TU_S_IFREG | 0600, 0, 0, now, file), "preallocate");
    const auto length = uint64_t(512) * bytes;
    check(writer.reserve(file, 0, length, now, 4096, TU_FALLOC_FL_KEEP_SIZE), "keep size");
    assert(!file.size && file.sectors >= length / 512);
    sectors = file.sectors;
    check(writer.truncate(file, bytes + 1, now), "grow into reservation");
    assert(file.sectors == sectors);
    check(writer.reserve(file, 0, length, now, 4096), "reserve 512 blocks");
    check(writer.sync(), "reservation commit");
    if (fs.journaled())
        check(writer.checkpoint(), "inspect reservation on primary media");
    assert(file.size == length && fs.has_storage(file, 0, length) == 1);
    const auto reserved_sectors = file.sectors;
    check(writer.reserve(file, 7, length - 7, now, 4096), "repeat reservation");
    assert(file.sectors == reserved_sectors);
    const auto* tree = reinterpret_cast<const uint8_t*>(file.blocks);
    // Small block groups may fragment even this first reservation across
    // several external leaves. Follow the left edge on the committed media.
    for (auto depth = htree::u16(tree + 6); depth; --depth) {
        const auto child = ext4::combine(htree::u32(tree + 16), htree::u16(tree + 20));
        assert(child && child < fs.blocks());
        tree = disk.data + child * bytes;
        assert(htree::u16(tree + 6) == depth - 1);
    }
    assert(htree::u16(tree + 2) && htree::u16(tree + 16) > ext4::initialized_limit);
    const auto physical = ext4::combine(htree::u32(tree + 20), htree::u16(tree + 18));
    memset(disk.data + physical * bytes, 0xb7, bytes);
    check(fs.read(file, 0, readback, bytes), "reserved read");
    for (unsigned i = 0; i < bytes; ++i)
        assert(readback[i] == 0);
    check(writer.write(file, 11, contents, 23, now), "partial conversion");
    check(fs.read(file, 0, readback, bytes), "initialized range");
    for (unsigned i = 0; i < bytes; ++i)
        assert(readback[i] == (i >= 11 && i < 34 ? contents[i - 11] : 0));
    check(writer.write(file, 303 * bytes + 1, contents, 9, now), "split conversion");
    check(writer.truncate(file, 400 * bytes + 3, now, 51), "truncate unwritten extent");
    check(writer.create(other, "large", TU_S_IFREG | 0600, 0, 0, now, file), "create large");
    for (unsigned i = 0; i < 1024; ++i)
        check(writer.write(file, file.size, contents, bytes * 4, now), "append");
    sectors = file.sectors;
    check(writer.reserve(file, bytes + 1, 128 * bytes, now, 4096, TU_FALLOC_FL_ZERO_RANGE),
          "zero initialized run");
    assert(file.size == 4096 * bytes && file.sectors >= sectors);
    assert(fs.seek_range(file, 2 * bytes, true) == long(129 * bytes));
    assert(fs.has_storage(file, 2 * bytes, 127 * bytes) == 1);
    check(fs.read(file, 129 * bytes - 2, readback, 5), "zero range tail");
    assert(!memcmp(readback, "\0\0\0\10\11", 5));
    check(writer.reserve(file, bytes, 129 * bytes, now, 4096, punch), "punch unwritten");
    assert(fs.has_storage(file, bytes, 129 * bytes) == 0);
    assert(fs.seek_range(file, bytes, true) == long(130 * bytes));
    check(writer.truncate(file, 0, now), "truncate");
    check(writer.write(file, 0, contents, 4096 + 7, now), "partial EOF block");
    check(writer.reserve(file, 0, 3 * 4096, now, 64, TU_FALLOC_FL_KEEP_SIZE), "reserve EOF");
    check(writer.reserve(file, 4096, 8, now, 64, punch), "punch across EOF");
    assert(file.size == 4096 + 7 && file.sectors == 2 * 4096 / 512);
    check(writer.truncate(file, 12288, now), "grow through reservation");
    assert(!fs.has_storage(file, 4096, 4096) && fs.has_storage(file, 8192, 4096) == 1);
    check(fs.read(file, 4095, readback, 8), "punch EOF read");
    assert(readback[0] == contents[4095]);
    for (unsigned i = 1; i < 8; ++i)
        assert(!readback[i]);
    check(writer.truncate(file, 0, now), "drop EOF reservations");
    check(writer.unlink(other, "large", file, false, now), "unlink large");
    check(writer.drop(file, now), "drop");
    const auto n = bytes == 1024 ? 2200u : 280u;
    for (unsigned i = 0; i < n; ++i) {
        char name[160];
        snprintf(name, sizeof(name), "entry-%0128u", i);
        check(writer.create(dir, name, TU_S_IFREG | 0644, 0, 0, now, file), "htree create");
    }
    assert(dir.flags & htree::indexed);
    const bool cold = bytes == 1024 && writer.groups() >= 4 &&
                      (htree::u32(disk.data + 1124) & ext4::metadata_csum);
    Inode distant;
    if (cold) {
        check(writer.create(other, "distant", TU_S_IFREG | 0600, 0, 0, now, distant),
              "cold-create");
        distant.allocation_group = writer.groups() - 1;
        check(writer.write(distant, 0, contents, bytes, now), "cold-write");
        assert(distant.allocation_group == writer.groups() - 1);
    }
    check(writer.close(), "close");
    if (cold) {
        const auto ino_group = (file.number - 1) / htree::u32(disk.data + 1024 + 40);
        assert(ino_group);
        auto& block_bad = disk.data[work.groups[distant.allocation_group].block_bitmap * bytes + 7];
        auto& inode_bad = disk.data[work.groups[ino_group].inode_bitmap * bytes + 2];
        block_bad ^= 1;
        inode_bad ^= 1;
        Workspace temp;
        Volume probe;
        check(probe.open(disk.reader(), temp, false, Format::ext4), "lazy mount");
        // Opening a cold filesystem does not scan unrelated bitmap blocks.
        // Failed proofs never admit the map, even on a repeat access.
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            assert(probe.inode(file.number, victim) == -TU_EIO);
            assert(probe.read(distant, 0, readback, bytes) == -TU_EIO);
        }
        block_bad ^= 1;
        inode_bad ^= 1;
        check(probe.inode(file.number, victim), "cold-inode");
        check(probe.read(distant, 0, readback, bytes), "cold-read");
        assert(!memcmp(contents, readback, bytes));
        puts("PASS: deferred ext4 bitmap verification and corruption refusal");
    }
    Volume mounted;
    Workspace again;
    check(mounted.open(disk.reader(), again, false, Format::ext4), "reopen");
    check(mounted.inode(dir.number, dir), "directory");
    for (unsigned i = 0; i < n; ++i) {
        char name[160];
        snprintf(name, sizeof(name), "entry-%0128u", i);
        check(mounted.lookup(dir, name, file), "htree lookup");
    }
    printf("PASS: ext4 mutations, deep splits, unwritten conversion, trim, index and remount\n");
}

// Replace the only root policy in a data-journalled transaction. The guest
// fixture cuts power after the commit block but before any home checkpoint.
static void replace_policy(Disk& disk, bool mismatch) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    ext4::JournalOptions opts;
    opts.data = ext4::DataMode::journal;
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, opts), "policy open");
    Inode root, etc, file, victim;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(fs.lookup(root, "etc", etc), "etc");
    check(writer.create(etc, "new", TU_S_IFREG | 0644, 0, 0, now, file), "create");
    // Recover a complete table, including a root selector beyond the first
    // 64 KiB and 128 entries. A short preview must never authorize a repair.
    std::string text;
    for (unsigned i = 0; i < 2048; ++i)
        text += "disk1p1 /other" + std::to_string(i) + " ext4 ro,noauto 0 0\n";
    text += mismatch ? "disk0p2 / ext4 rw 0 1\n" : "disk0p1 / ext4 rw,data=journal 0 1\n";
    assert(text.size() > 65536);
    for (size_t at = 0; at < text.size();) {
        const auto bytes = std::min<size_t>(fs.block_bytes(), text.size() - at);
        assert(writer.write(file, at, text.data() + at, bytes, now) == long(bytes));
        at += bytes;
    }
    check(writer.rename(etc, "new", etc, "fstab", file, victim, now), "replace fstab");
    assert(victim.number && !victim.links);
    check(writer.drop(victim, now), "close old fstab");
    check(writer.sync(), "policy sync");
    assert(writer.journal_stats().commits == 1);
}

static ext4::JournalOptions options_for(const char* mode) {
    ext4::JournalOptions opts;
    if (!strcmp(mode, "journal"))
        opts.data = ext4::DataMode::journal;
    else if (!strcmp(mode, "writeback"))
        opts.data = ext4::DataMode::writeback;
    else {
        assert(!strcmp(mode, "ordered"));
        opts.data = ext4::DataMode::ordered;
    }
    Disk::batched(opts);
    return opts;
}

// Verify routing before the commit as well as contents after recovery.
// A +j overwrite must leave the old home bytes untouched until JBD2 seals
// the transaction. An ordinary sibling still takes the direct data route.
static void journal_override(Disk& disk, const char* mode) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, options_for(mode)), "journal");
    const auto& fs = writer.volume();
    const auto bytes = fs.block_bytes();
    constexpr unsigned now = 1797000000;
    Inode root, inherited, sibling;
    check(fs.inode(2, root), "root");
    check(writer.file_flags(root, root.flags | TU_FS_JOURNAL_DATA_FL, now), "set +j");
    check(writer.create(root, "logged", TU_S_IFREG | 0600, 0, 0, now, inherited), "create");
    check(writer.file_flags(root, root.flags & ~TU_FS_JOURNAL_DATA_FL, now), "clear +j");
    check(writer.create(root, "plain", TU_S_IFREG | 0600, 0, 0, now, sibling), "create");
    assert(inherited.journal_data() && !sibling.journal_data());
    uint8_t data[4096];
    memset(data, 'a', bytes);
    for (auto* file : {&inherited, &sibling})
        assert(writer.write(*file, 0, data, bytes, now) == long(bytes));
    check(writer.checkpoint(), "base");
    // Discard the original decoded flags before exercising the data route.
    const auto ino = inherited.number;
    inherited = {};
    check(fs.inode(ino, inherited), "read +j from media");
    assert(inherited.journal_data());
    disk.record(1, nullptr, 0);
    auto home = [&](const Inode& file) {
        file_pages::Range run;
        check(fs.range(file, 0, bytes, run), "block mapping");
        assert(run.valid() && !run.hole && run.bytes == bytes);
        return disk.data + run.disk;
    };
    for (unsigned i = 0; i < 2; ++i) {
        memset(data, 'b' + i, bytes);
        assert(writer.write(sibling, 0, data, bytes, now + i) == long(bytes));
        assert(writer.write(inherited, 0, data, bytes, now + i) == long(bytes));
        auto* prior = home(inherited);
        for (unsigned n = 0; n < bytes; ++n)
            assert(prior[n] == 'a' + i);
        assert(!memcmp(home(sibling), data, bytes));
        check(writer.sync(), "joint fsync");
        assert(!memcmp(home(inherited), data, bytes));
        disk.record(2 + i, nullptr, 0);
    }
    check(writer.file_flags(inherited, 0, now + 2), "disable override");
    memset(data, 'z', bytes);
    assert(writer.write(inherited, 0, data, bytes, now + 2) == long(bytes));
    assert(!memcmp(home(inherited), data, bytes));
    check(writer.sync(), "ordinary file");
    disk.record(4, nullptr, 0);
}

// Stage a package replacement, hold the replaced inode open across a
// checkpoint, and move a populated directory over an empty one. A replay
// must preserve both names of the new inode and its external ACL block.
static void namespace_edits(Disk& disk, const char* mode) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, options_for(mode)), "install");
    const auto block = fs.block_bytes();
    Inode root, a, b, file, newer, cache, tmp, retired, displaced;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    auto make = [&](Inode& p, const char* name, Inode& child, bool dir) {
        const auto mode = dir ? TU_S_IFDIR | 0755 : TU_S_IFREG | 0600;
        check(writer.create(p, name, mode, 1001, 1002, now, child), "new object");
    };
    make(root, "a", a, true);
    make(root, "b", b, true);
    make(a, "current", file, false);
    make(a, "cache", cache, true);
    make(b, "cache", tmp, true);
    make(b, "next", newer, false);
    check(writer.link(cache, "alias", newer, now), "link alias");

    security::PosixAcl acl;
    const unsigned names = 80;
    auto* entries = acl.prepare(names + 4);
    assert(entries);
    entries[0] = {UINT32_MAX, 1, 6};
    for (unsigned n = 1; n <= names; ++n)
        entries[n] = {5000 + n, 2, 4};
    entries[names + 1] = {UINT32_MAX, 4, 0};
    entries[names + 2] = {UINT32_MAX, 16, 4};
    entries[names + 3] = {UINT32_MAX, 32, 0};
    check(writer.acl(newer, false, acl, now), "external ACL");
    assert(newer.xattr && newer.links == 2);
    uint8_t data[4096];
    memset(data, 'a', block);
    check(writer.write(file, 0, data, block, now), "prior version");
    memset(data, 'b', block);
    check(writer.write(newer, 0, data, block, now), "new version");
    check(writer.sync(), "commit staging");
    disk.record(1, nullptr, 0);

    memset(data, 'c', block);
    check(writer.write(newer, block, data, block, now + 1), "finish version");
    check(writer.sync(), "sync contents");
    disk.record(2, nullptr, 0);

    check(writer.rename(b, "next", a, "current", newer, retired, now + 2), "publish file");
    assert(!retired.links && retired.number == file.number && newer.links == 2);
    check(writer.sync(), "sync parents");
    disk.record(3, nullptr, 0);

    check(writer.rename(a, "cache", b, "cache", cache, displaced, now + 3), "move tree");
    assert(!displaced.links && displaced.number == tmp.number);
    check(writer.sync(), "sync moved tree");
    disk.record(4, nullptr, 0);

    check(writer.drop(retired, now + 4), "close older orphan");
    assert(writer.unlink(b, "cache", cache, true, now + 4) == -TU_ENOTEMPTY);
    check(writer.unlink(cache, "alias", newer, false, now + 4), "remove alias");
    check(writer.unlink(b, "cache", cache, true, now + 4), "remove directory");
    check(writer.drop(cache, now + 4), "retire directory");
    check(writer.drop(displaced, now + 4), "retire other orphan");
    check(writer.sync(), "finish");
    disk.record(5, nullptr, 0);
    check(writer.close(), "unmount");
}

// Hand a different inode exactly the same three physical blocks as a
// previous (fast-committed) owner. Its first data write must never destroy
// bytes still reachable from the previous recovery point.
static void recycle(Disk& disk, const char* mode) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    auto opts = options_for(mode);
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, opts), "reuse");
    const auto block = fs.block_bytes();
    Inode root, file, sink;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "prior", TU_S_IFREG | 0600, 0, 0, now, file), "prior");
    check(writer.create(root, "next", TU_S_IFREG | 0600, 0, 0, now, sink), "next");
    uint8_t data[32768];
    memset(data, 'A', sizeof(data));
    check(writer.write(file, 0, data, 8 * block, now), "first 8");
    assert(file.allocation_next >= 8);
    const auto group = file.allocation_group;
    const auto first = file.allocation_next - 7;
    check(writer.sync(), "commit prior");
    check(writer.write(file, file.size, data, block, now + 1), "append 1");
    check(writer.sync(), "seal prior");
    disk.record(1, nullptr, 0);
    check(writer.reserve(file, block, 3 * block, now, 64,
                         TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE),
          "free 3");
    check(writer.reserve(file, 4 * block, 3 * block, now, 64, TU_FALLOC_FL_ZERO_RANGE), "zero 3");
    sink.allocation_group = group;
    sink.allocation_next = first;
    sink.allocation_end = first + 3;
    check(writer.reserve(sink, 0, 3 * block, now, 64, TU_FALLOC_FL_KEEP_SIZE), "recycle");
    const auto* tree = reinterpret_cast<const uint8_t*>(sink.blocks);
    const auto* old = reinterpret_cast<const uint8_t*>(file.blocks);
    assert(htree::u16(old + 6) == 0 && htree::u16(tree + 6) == 0);
    assert(htree::u32(tree + 20) == htree::u32(old + 20) + 1 && htree::u16(tree + 16) == 32771);
    memset(data, 'B', sizeof(data));
    check(writer.write(sink, 0, data, 3 * block, now + 2), "change ownership");
    check(writer.sync(), "seal new owner");
    disk.record(2, nullptr, 0);
}

static void journal(Disk& disk, const char* mode) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    auto opts = options_for(mode);
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, opts), "journal");
    const auto block = fs.block_bytes();
    Inode root, file, orphan;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "committed", TU_S_IFREG | 0640, 0, 0, now, file), "create");
    uint8_t contents[65536]{0xc0, 0x3b, 0x39, 0x98};
    for (unsigned i = 4; i < sizeof(contents); ++i)
        contents[i] = uint8_t(i + 42);
    // More than one descriptor's worth of data at 1 KiB. Exercise JBD2 escaping.
    for (unsigned i = 0; i < 6; ++i)
        check(writer.write(file, file.size, contents, block * 16, now), "payload");
    assert(!writer.journal_stats().commits);
    check(writer.sync(), "initial commit");
    assert(writer.journal_stats().commits == 1);
    disk.record(1, nullptr, 0);
    check(writer.write(file, file.size, contents, block, now + 1), "append");
    check(writer.sync(), "append sync");
    disk.record(2, nullptr, 0);
    check(writer.write(file, file.size, contents, block, now + 2), "append 2");
    check(writer.sync(), "append sync 2");
    disk.record(3, nullptr, 0);
    auto stats = writer.journal_stats();
    assert(stats.fast == (opts.data == ext4::DataMode::journal ? 0u : 2u));
    check(writer.create(root, "discard", TU_S_IFREG | 0600, 0, 0, now, orphan), "orphan create");
    check(writer.write(orphan, 0, contents, block, now), "orphan data");
    check(writer.unlink(root, "discard", orphan, false, now), "orphan unlink");
    check(writer.sync(), "orphan commit");
    disk.record(4, nullptr, 0);
    check(writer.drop(orphan, now), "orphan drop");
    check(writer.close(), "close");
}

// Crash immediately after fsync, before a full commit or a clean unmount.
// An unwritten extent must replay as initialized only over the changed range.
static void convert(Disk& disk) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    check(writer.open(disk.writer(), work, *scratch, Format::ext4), "convert open");
    const auto bytes = fs.block_bytes();
    Inode root, file;
    check(fs.inode(2, root), "root");
    check(fs.lookup(root, "allocation", file), "lookup preallocation");
    uint8_t data[4096];
    memset(data, 'x', sizeof(data));
    constexpr unsigned now = 1797000000;
    check(writer.write(file, 3 * bytes + 17, data, bytes - 34, now), "convert");
    check(writer.sync(), "conversion sync");
    auto stats = writer.journal_stats();
    printf("Unwritten conversion: %llu full and %llu fast commits\n",
           (unsigned long long)stats.commits, (unsigned long long)stats.fast);
    assert(stats.commits + stats.fast == 1);
}

static void shrink(Disk& disk) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    const auto& fs = writer.volume();
    auto io = disk.writer();
    disk.periodic = &writer;
    io.checkpoint = [](void* context) {
        auto& d = *static_cast<Disk*>(context);
        check(d.periodic->checkpoint(), "truncate checkpoint");
        d.record(2, nullptr, 0);
    };
    check(writer.open(io, work, *scratch, Format::ext4), "open");
    const auto bytes = fs.block_bytes();
    Inode root, file, open;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "held", TU_S_IFREG | 0600, 0, 0, now, open), "held");
    check(writer.unlink(root, "held", open, false, now), "unlink");
    check(writer.create(root, "shrinking", TU_S_IFREG | 0600, 0, 0, now, file), "create");
    uint8_t contents[65536];
    memset(contents, 'z', sizeof(contents));
    for (unsigned i = 0; i < 4; ++i)
        check(writer.write(file, file.size, contents, 16 * bytes, now), "append");
    check(writer.sync(), "sync");
    disk.record(1, nullptr, 0);
    check(writer.truncate(file, 3 * bytes + 37, now, 9), "truncate");
    check(writer.drop(open, now), "drop");
    check(writer.close(), "close");
    disk.record(3, nullptr, 0);
}

// Enumerate every submission and completion boundary, including the initial
// dirty marker, first transaction, fast commit, folding and clean shutdown.
static void failures(Disk& image, bool fallback) {
    auto scratch = std::make_unique<MutationWorkspace>();
    constexpr unsigned now = 1797000000;
    unsigned positions = 0;
    for (const auto mode :
         {ext4::DataMode::ordered, ext4::DataMode::writeback, ext4::DataMode::journal}) {
        unsigned attempts = 0;
        for (unsigned at = 0; !at || at <= attempts; ++at) {
            for (auto completed : {false, true}) {
                assert(!madvise(image.data, image.size, MADV_DONTNEED));
                Disk disk{image.data, image.size};
                disk.interrupt = at;
                disk.decline_fua = fallback;
                disk.lost_completion = completed;
                Workspace geometry;
                Mutator writer;
                ext4::JournalOptions options;
                options.data = mode;
                Disk::batched(options);
                auto exercise = [&]() -> long {
                    if (auto e =
                            writer.open(disk.writer(), geometry, *scratch, Format::ext4, options))
                        return e;
                    const auto& fs = writer.volume();
                    Inode root, file;
                    if (auto e = fs.inode(2, root))
                        return e;
                    if (auto e = writer.create(root, "fault", TU_S_IFREG | 0600, 0, 0, now, file))
                        return e;
                    uint8_t contents[4096]{0xc0, 0x3b, 0x39, 0x98};
                    uint64_t previous = 0;
                    for (unsigned i = 0; i < 2; ++i) {
                        const auto n =
                            writer.write(file, file.size, contents, fs.block_bytes(), now);
                        if (n != fs.block_bytes())
                            return n;
                        const auto target = writer.dirty_epoch();
                        assert(!writer.synced(target));
                        if (i)
                            assert(writer.synced(previous));
                        previous = target;
                        if (auto e = writer.sync())
                            return e;
                        assert(writer.synced(target));
                    }
                    return writer.close();
                };
                const auto result = exercise();
                if (!at) {
                    assert(!result && !disk.poisoned);
                    assert((disk.seals > 0) ==
                           (writer.volume().block_bytes() == 4096 && !fallback));
                    attempts = disk.attempts;
                    break;
                }
                assert(result == -TU_EIO && disk.failed && disk.poisoned && disk.attempts == at);
                assert(!writer.synced(0));
                assert(writer.checkpoint() == -TU_EIO && writer.sync() == -TU_EIO);
                assert(writer.close() == -TU_EIO && disk.attempts == at);
                ++positions;
            }
        }
    }
    printf("PASS: ext4 refused further mutation after %u submission or completion failures\n",
           positions);
}

// One durable tail for hundreds of appends, including a hole between
// contiguous runs. Leave the journal live for an independent Linux replay.
static void fast_ranges(Disk& disk) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    auto opts = ext4::JournalOptions{};
    Disk::batched(opts);
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4, opts), "open");
    const auto& fs = writer.volume();
    Inode root, file;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "committed", TU_S_IFREG | 0600, 0, 0, now, file), "create");
    // Materialize a nonempty extent before the first sealed commit.
    uint8_t data[4096]{};
    auto bytes = fs.block_bytes();
    assert(writer.write(file, 0, data, bytes, now) == long(bytes));
    check(writer.sync(), "start");
    for (unsigned i = 1; i < 512; ++i) {
        if (i == 256)
            continue;
        memset(data, i % 251, bytes);
        assert(writer.write(file, uint64_t(i) * bytes, data, bytes, now + i) == long(bytes));
    }
    // A final in-place update must not overwrite the preceding range TLV.
    memset(data, 0xaa, bytes);
    assert(writer.write(file, 0, data, bytes, now + 512) == long(bytes));
    check(writer.sync(), "range commit");
    const auto stats = writer.journal_stats();
    assert(stats.commits == 1 && stats.fast == 1);
    puts("PASS: ext4 fast commit coalesced 510 appends, hole and overwrite");
}

// The first two group syncs each span multiple FC blocks, even at
// 4 KiB. Fold them into a checkpoint and reuse the same space with
// a one-block sync followed by another multi-block chain.
static void fast_group(Disk& disk) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    ext4::JournalOptions opts{};
    Disk::batched(opts);
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4, opts), "fast group");
    constexpr unsigned files = 40, now = 1797000000;
    const auto size = writer.volume().block_bytes();
    auto nodes = std::make_unique<Inode[]>(files);
    Inode root;
    check(writer.volume().inode(2, root), "root");
    for (unsigned i = 0; i < files; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "part-%02u", i);
        check(writer.create(root, name, TU_S_IFREG | 0600, 0, 0, now, nodes[i]), name);
    }
    check(writer.checkpoint(), "group base");
    disk.record(1, nullptr, 0);
    for (unsigned round = 0; round < 4; ++round) {
        if (round == 2)
            check(writer.checkpoint(), "restart FC epoch");
        const auto before = writer.journal_stats();
        for (unsigned i = 0; i < files; ++i) {
            if ((round == 2 && i) || (round == 3 && !i))
                continue;
            uint8_t data[4096];
            memset(data, 1 + round * files + i, size);
            check(writer.write(nodes[i], nodes[i].size, data, size, now + round), "group append");
        }
        check(writer.sync(), "group synchronization");
        const auto after = writer.journal_stats();
        assert(after.fast == before.fast + 1 && before.commits == after.commits);
        const auto added = after.logged_blocks - before.logged_blocks;
        assert(round == 2 ? added == 1 : added >= 2);
        disk.record(2 + round, nullptr, 0);
    }
    puts("PASS: multi-block FC, four publications across two journal epochs");
}

// Replaying an external extent tree may allocate metadata. Older e2fsck
// can choose the data location of the next file in the same FC epoch.
// Keep the original tree block addresses in the physical journal instead.
static void interleaved(Disk& disk) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    ext4::JournalOptions opts{};
    Disk::batched(opts);
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4, opts), "open");
    const auto& fs = writer.volume();
    Inode root, a, b;
    constexpr unsigned now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "tree", TU_S_IFREG | 0600, 0, 0, now, a), "tree");
    check(writer.create(root, "peer", TU_S_IFREG | 0600, 0, 0, now, b), "peer");
    uint8_t data[4096];
    const auto bytes = fs.block_bytes();
    for (unsigned i = 0; i < 5; ++i) {
        memset(data, i + 1, bytes);
        assert(writer.write(a, uint64_t(2 * i) * bytes, data, bytes, now) == long(bytes));
    }
    check(writer.checkpoint(), "external extent base");
    const auto initial = writer.journal_stats();
    for (unsigned i = 0; i < 8; ++i) {
        auto& node = i % 2 ? b : a;
        memset(data, i + 6, bytes);
        assert(writer.write(node, node.size, data, bytes, now) == long(bytes));
        check(writer.sync(), "interleaved commit");
    }
    const auto stats = writer.journal_stats();
    assert(stats.commits >= initial.commits + 4 && stats.fast <= initial.fast + 4);
}

// The gap and a durable scan terminator consume two blocks. Require a
// precise error for explicit fast_commit when even one record cannot fit.
static void small_fast_log(Disk& disk, bool fits) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    ext4::JournalOptions opts{};
    Disk::batched(opts);
    opts.require_fast = true;
    if (!fits) {
        Mutator strict;
        assert(strict.open(disk.writer(), geometry, *scratch, Format::ext4, opts) == -TU_ENOTSUP);
        opts.require_fast = false;
    }
    Mutator writer;
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4, opts), "tiny log");
    assert(writer.fast_enabled() == fits);
    const auto& fs = writer.volume();
    Inode root, file;
    constexpr uint32_t now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "sparse", TU_S_IFREG | 0600, 0, 0, now, file), "create");
    check(writer.sync(), "initial commit");
    const auto bytes = fs.block_bytes();
    uint8_t contents[4096];
    for (unsigned i = 0; i < 32; ++i) {
        memset(contents, i + 1, bytes);
        assert(writer.write(file, 2 * i * bytes, contents, bytes, now + i) == long(bytes));
        check(writer.sync(), "sparse sync");
    }
    // Once the extent tree moves out of i_block, consecutive fsyncs
    // should consume the circular journal without repeated checkpoints.
    const auto stats = writer.journal_stats();
    assert((fits ? stats.fast == 2 : !stats.fast) && stats.checkpoints < 8);
}

static void rollover(Disk& disk, bool fast) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    auto opts = ext4::JournalOptions{};
    Disk::batched(opts);
    opts.data = fast ? ext4::DataMode::ordered : ext4::DataMode::journal;
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4, opts), "open");
    const auto& fs = writer.volume();
    Inode root, file;
    constexpr uint32_t now = 1797000000;
    check(fs.inode(2, root), "root");
    check(writer.create(root, "wrap", TU_S_IFREG | 0600, 0, 0, now, file), "create");
    check(writer.sync(), "initial commit");
    const auto bytes = fs.block_bytes();
    uint8_t contents[4096];
    // The fixture has a 4 MiB journal. Force both the circular JBD2 log
    // and the fast-commit area to roll over at least twice before a crash.
    const unsigned rounds = fast ? 700 : 2600;
    for (unsigned i = 0; i < rounds; ++i) {
        memset(contents, i % 251, bytes);
        assert(writer.write(file, file.size, contents, bytes, now + i) == long(bytes));
        check(writer.sync(), "sync");
    }
    const auto stats = writer.journal_stats();
    if (fast)
        assert(stats.commits > 2 && stats.fast > 600);
    else {
        assert(stats.fast == 0 && stats.logged_blocks > 2 * 4096);
        assert(stats.checkpoints && stats.checkpoints < stats.commits / 2);
    }
    printf("PASS: ext4 journal rollover, %llu full, %llu fast commits\n",
           (unsigned long long)stats.commits, (unsigned long long)stats.fast);
}

// Fill every orphan slot, force overflow onto s_last_orphan, then free
// out of order. Leave both formats live for an independent crash replay.
static void orphan_overflow(Disk& disk) {
    auto scratch = std::make_unique<MutationWorkspace>();
    Workspace work;
    Mutator writer;
    check(writer.open(disk.writer(), work, *scratch, Format::ext4), "orphan mount");
    const auto& slots = work.orphans;
    assert(slots.count == 2 && (htree::u32(disk.data + 1124) & ext4::orphan_present));
    const auto capacity = slots.entries * slots.count;
    const auto total = capacity + 19;
    auto files = std::make_unique<Inode[]>(total);
    Inode root;
    constexpr unsigned now = 1797000000;
    check(writer.volume().inode(2, root), "root");
    auto unlinked = [&](Inode& file) {
        check(writer.create(root, "hold", TU_S_IFREG | 0600, 0, 0, now, file), "hold");
        check(writer.unlink(root, "hold", file, false, now), "unlink");
    };
    // Only the first, partly occupied table block needs to be read.
    // Observe the next entirely unused one and check adjacent generations.
    unlinked(files[0]);
    assert(!files[0].orphan_slot);
    const auto size = writer.volume().block_bytes();
    const auto records = size / htree::u16(disk.data + 1024 + 88);
    const auto page = (files[0].number - 1) / records + 1;
    disk.watch_first = (work.groups[0].table + page) * size;
    disk.watch_end = disk.watch_first + size;
    for (unsigned i = 1; i < total; ++i) {
        unlinked(files[i]);
        if (files[i].number == page * records + 1) {
            assert(!disk.watch_reads);
            disk.watch_end = 0;
        }
        assert(files[i].orphan_slot == (i < capacity ? uint64_t(i) : UINT64_MAX));
    }
    assert(!disk.watch_end);
    assert(writer.close() == -TU_EBUSY && slots.available == UINT32_MAX);
    check(writer.checkpoint(), "checkpoint full orphan file");
    auto generations = std::make_unique<uint32_t[]>(htree::u32(disk.data + 1024));
    for (unsigned i = 0; i < total; i += 3) {
        generations[files[i].number - 1] = files[i].generation;
        check(writer.drop(files[i], now), "interleaved drop");
    }
    unsigned reused = 0;
    check(writer.sync(), "sync after out-of-order drop");
    for (unsigned i = 0; i < capacity; i += 3) {
        unlinked(files[i]);
        assert(files[i].orphan_slot < capacity);
        if (const auto previous = generations[files[i].number - 1]) {
            assert(files[i].generation == previous + 1);
            ++reused;
        }
    }
    assert(reused && slots.available == UINT32_MAX);
    check(writer.sync(), "sync full orphan file and chain");
}

static void large_directory(Disk& disk) {
    Workspace geometry;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    check(writer.open(disk.writer(), geometry, *scratch, Format::ext4), "large directory");
    const auto& fs = writer.volume();
    Inode root, parent, child, sibling, victim;
    constexpr uint32_t now = 1797000000;
    check(fs.inode(2, root), "root");
    auto mkdir = [&](Inode& dir, const char* name, Inode& node) {
        check(writer.create(dir, name, TU_S_IFDIR | 0755, 1500, 1000, now, node), name);
    };
    mkdir(root, "tree", parent);
    mkdir(root, "sibling", sibling);
    // Four long names at most fit a checksummed 1 KiB leaf. This forces
    // the directory past a full classic HTree as well as DIR_NLINK.
    constexpr unsigned total = 65020;
    char name[240];
    for (unsigned i = 0; i < total; ++i) {
        snprintf(name, sizeof(name), "d%0210u", i);
        mkdir(parent, name, child);
        assert(parent.links == (i + 3 > 65000 ? 1 : i + 3));
    }
    assert(parent.flags & htree::indexed);
    check(writer.sync(), "large sync");
    check(fs.inode(parent.number, parent), "reread");
    assert(parent.links == 1);
    check(writer.rename(parent, name, sibling, "move", child, victim, now), "move from saturated");
    assert(parent.links == 1 && sibling.links == 3);
    check(writer.rename(sibling, "move", parent, name, child, victim, now), "move to saturated");
    assert(parent.links == 1 && sibling.links == 2);
    check(writer.unlink(parent, name, child, true, now), "remove subdirectory");
    assert(parent.links == 1);
    check(writer.drop(child, now), "remove child");
    check(writer.close(), "close");

    Volume mounted;
    Workspace stable;
    check(mounted.open(disk.reader(), stable, false, Format::ext4), "reopen");
    check(mounted.inode(parent.number, parent), "reload");
    assert(parent.links == 1);
    uint8_t header[32];
    check(mounted.read(parent, 0, header, sizeof(header)), "HTree header");
    assert(header[30] == 2);
    for (unsigned i = 0; i < total - 1; i += 293) {
        snprintf(name, sizeof(name), "d%0210u", i);
        check(mounted.lookup(parent, name, child), "new child");
        assert(child.links == 2);
        check(mounted.lookup(child, "..", victim), "parent");
        assert(victim.number == parent.number);
    }
    printf("PASS: ext4 DIR_NLINK, three-level HTree growth, %u subdirectories and cold remount\n",
           total);
}

int main(int argc, char** argv) {
    assert(argc >= 2 && argc <= 4);
    const int fd = open(argv[1], O_RDWR);
    assert(fd >= 0);
    const size_t size = lseek(fd, 0, SEEK_END);
    Disk disk{
        static_cast<uint8_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0)),
        size};
    assert(disk.data != MAP_FAILED);
    if (argc == 4) {
        disk.trace = fopen(argv[3], "wb");
        assert(disk.trace);
        if (!strcmp(argv[2], "policy") || !strcmp(argv[2], "mismatch"))
            replace_policy(disk, !strcmp(argv[2], "mismatch"));
        else if (!strncmp(argv[2], "override-", 9))
            journal_override(disk, argv[2] + 9);
        else if (!strncmp(argv[2], "install-", 8))
            namespace_edits(disk, argv[2] + 8);
        else if (!strncmp(argv[2], "reuse-", 6))
            recycle(disk, argv[2] + 6);
        else if (!strcmp(argv[2], "fast-group"))
            fast_group(disk);
        else if (!strcmp(argv[2], "shrink"))
            shrink(disk);
        else
            journal(disk, argv[2]);
        assert(!fclose(disk.trace));
    } else if (argc == 3 && !strcmp(argv[2], "failures")) {
        failures(disk, false);
        if (htree::u32(disk.data + 1024 + 24) == 2)
            failures(disk, true);
    } else {
        if (argc == 2) {
            reads(disk);
            writes(disk);
        } else if (!strcmp(argv[2], "fast-none") || !strcmp(argv[2], "fast-one")) {
            small_fast_log(disk, !strcmp(argv[2], "fast-one"));
        } else if (!strcmp(argv[2], "orphan-overflow")) {
            orphan_overflow(disk);
        } else if (!strcmp(argv[2], "directories")) {
            large_directory(disk);
        } else if (!strcmp(argv[2], "fast-group")) {
            fast_group(disk);
        } else if (!strcmp(argv[2], "fast-ranges")) {
            fast_ranges(disk);
        } else if (!strcmp(argv[2], "interleaved")) {
            interleaved(disk);
        } else if (!strcmp(argv[2], "conversion")) {
            convert(disk);
        } else {
            assert(!strcmp(argv[2], "full-wrap") || !strcmp(argv[2], "fast-wrap"));
            rollover(disk, !strcmp(argv[2], "fast-wrap"));
        }
        assert(pwrite(fd, disk.data, size, 0) == ssize_t(size));
    }
    assert(!munmap(disk.data, size));
    close(fd);
}
