// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fat32_mutation.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstring>
#include <fstream>
#include <vector>
#include <memory>
#include <cstdio>
using namespace kernel;

struct Disk {
    std::vector<uint8_t> bytes;
    int remaining = -1;
    bool poisoned = false;
    unsigned syncs = 0;
    bool defer = false;
    long fence_error = 0;
    size_t largest_read = 0;
    uint64_t watched_start = 0, watched_end = 0;
    bool data_fenced = false, metadata_seen = false;

    partition::Writer writer() {
        const uint32_t sector = bytes[11] | uint32_t(bytes[12]) << 8;
        return {{this, bytes.size() / sector, sector,
                 [](void* p, uint64_t off, void* out, size_t n) {
                     auto& d = *static_cast<Disk*>(p);
                     if (off > d.bytes.size() || n > d.bytes.size() - off)
                         return false;
                     if (n > d.largest_read)
                         d.largest_read = n;
                     std::memcpy(out, d.bytes.data() + off, n);
                     return true;
                 }},
                this,
                [](void* p, uint64_t off, const void* in, size_t n) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    if (d.remaining == 0)
                        return -TU_EIO;
                    if (d.remaining > 0)
                        --d.remaining;
                    if (off > d.bytes.size() || n > d.bytes.size() - off)
                        return -TU_EIO;
                    if (d.watched_end && off < d.watched_end && off + n > d.watched_start) {
                        assert(d.data_fenced); // Fresh cluster bytes precede FAT reachability.
                        d.metadata_seen = true;
                    }
                    std::memcpy(d.bytes.data() + off, in, n);
                    return 0;
                },
                [](void* p) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    if (!d.fence_error)
                        d.data_fenced = true;
                    ++d.syncs;
                    return static_cast<Disk*>(p)->fence_error;
                },
                [](void* p, long) { static_cast<Disk*>(p)->poisoned = true; },
                nullptr,
                nullptr,
                defer};
    }
};

void test_alias_collisions(const Disk& image, uint64_t now) {
    Disk disk{image.bytes};
    auto work = std::make_unique<fat32::MutationWorkspace>();
    fat32::Entry directory;
    {
        fat32::Mutator m;
        assert(!m.open(disk.writer(), *work));
        auto root = m.volume().root();
        assert(!m.create(root, "crowded", true, now, directory));
        assert(!m.close());
    }
    auto get32 = [](const uint8_t* p) {
        return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    };
    const auto* boot = disk.bytes.data();
    const auto sector = disk.writer().reader.sector_bytes;
    const auto cluster_bytes = sector * boot[13], slots = cluster_bytes / 32;
    const auto fat_bytes = uint64_t(get32(boot + 36)) * sector;
    const auto fat_start = uint64_t(boot[14] | unsigned(boot[15]) << 8) * sector;
    const auto data = fat_start + fat_bytes * boot[16];
    constexpr unsigned collisions = 4100;
    constexpr const char name[] = "name with aliases";
    uint32_t hash = 2166136261u;
    for (const char* c = name; *c; ++c)
        hash = (hash ^ uint8_t(*c)) * 16777619u;
    const uint32_t extra = (collisions + 2) / slots + 1;
    const uint32_t last = (uint64_t(get32(boot + 32)) * sector - data) / cluster_bytes + 1;
    const auto first = last - extra + 1;
    const bool mirrored = !(boot[40] & 0x80);
    const unsigned active = mirrored ? 0 : boot[40] & 15;
    auto set_link = [&](uint32_t index, uint32_t next) {
        for (unsigned copy = active; copy < (mirrored ? boot[16] : active + 1); ++copy) {
            auto* p = disk.bytes.data() + fat_start + fat_bytes * copy + index * 4;
            for (unsigned byte = 0; byte < 4; ++byte)
                p[byte] = next >> (byte * 8);
        }
    };
    set_link(directory.cluster, first);
    for (uint32_t index = first; index <= last; ++index) {
        assert(!get32(boot + fat_start + fat_bytes * active + index * 4));
        set_link(index, index == last ? 0x0fffffff : index + 1);
    }
    for (unsigned i = 0; i < collisions; ++i) {
        const auto position = i + 2; // Preserve dot and dotdot.
        const auto cluster = position < slots ? directory.cluster : first + position / slots - 1;
        auto* raw = disk.bytes.data() + data + uint64_t(cluster - 2) * cluster_bytes +
                    position % slots * 32;
        char alias[9];
        std::snprintf(alias, sizeof(alias), "T%07X", (hash + i) & 0x0fffffff);
        std::memcpy(raw, alias, 8);
        std::memset(raw + 8, ' ', 3);
        raw[11] = 0x20;
    }
    fat32::Mutator m;
    assert(!m.open(disk.writer(), *work));
    fat32::Entry file, lookup;
    assert(!m.create(directory, name, false, now, file));
    char alias[9];
    std::snprintf(alias, sizeof(alias), "T%07X", (hash + collisions) & 0x0fffffff);
    assert(!m.volume().lookup(directory, alias, lookup) && lookup.identity == file.identity);
    assert(!m.close());
}

int main(int argc, char** argv) {
    assert(argc == 3);
    std::ifstream input(argv[1], std::ios::binary);
    Disk disk{{std::istreambuf_iterator<char>(input), {}}};
    auto work = std::make_unique<fat32::MutationWorkspace>();
    fat32::Mutator writer;
    assert(!writer.open(disk.writer(), *work));
    auto root = writer.volume().root();
    fat32::Entry dir, nested, file, victim, replaced, found;
    constexpr uint64_t now = 1793200000;
    assert(!writer.create(root, "new directory", true, now, dir));
    assert(!writer.create(dir, "nested", true, now, nested));
    assert(!writer.create(dir, "café ☃ file.txt", false, now, file));
    const char data[] = "persistent FAT32 bytes\n";
    assert(writer.write(file, 8193, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    std::vector<unsigned char> bytes(file.size);
    assert(!writer.volume().read(file, 0, bytes.data(), bytes.size()));
    for (unsigned i = 0; i < 8193; ++i)
        assert(!bytes[i]);
    assert(!std::memcmp(bytes.data() + 8193, data, sizeof(data) - 1));
    assert(!writer.truncate(file, 13, now));
    assert(!writer.truncate(file, 8192, now));
    bytes.resize(8192);
    assert(!writer.volume().read(file, 0, bytes.data(), bytes.size()));
    for (auto c : bytes)
        assert(!c);
    assert(!writer.truncate(file, 0, now));
    assert(writer.write(file, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    assert(!writer.create(nested, "victim", false, now, victim));
    assert(writer.write(victim, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    assert(!writer.rename(dir, file, nested, "victim", replaced, now));
    assert(replaced.identity == victim.identity && !replaced.linked);
    assert(!writer.drop(replaced));
    assert(writer.unlink(dir, nested, true, now) == -TU_ENOTEMPTY);
    assert(writer.rename(root, dir, nested, "cycle", replaced, now) == -TU_EINVAL);
    assert(!writer.rename(dir, nested, root, "moved", replaced, now));
    assert(!writer.rename(nested, file, nested, "ViCtIm", replaced, now));
    assert(!writer.volume().lookup(nested, "victim", found));
    assert(!std::strcmp(found.name, "ViCtIm"));
    assert(!writer.unlink(nested, file, false, now));
    // Unlink does not release storage until the last open inode is retired.
    assert(!writer.volume().read(file, 0, bytes.data(), sizeof(data) - 1));
    assert(!std::memcmp(bytes.data(), data, sizeof(data) - 1));
    assert(!writer.drop(file));
    assert(!writer.unlink(root, nested, true, now) && !writer.drop(nested));
    assert(!writer.unlink(root, dir, true, now) && !writer.drop(dir));
    assert(!writer.create(root, "persist.txt", false, now, file));
    assert(writer.write(file, 0, data, sizeof(data) - 1, now) == sizeof(data) - 1);
    const auto saved = disk.bytes;
    assert(writer.create(root, "PERSIST.TXT", false, now, found) == -TU_EEXIST);
    assert(writer.create(root, "bad:name", false, now, found) == -TU_EINVAL);
    assert(disk.bytes == saved);
    assert(!writer.close());
    std::ofstream output(argv[2], std::ios::binary);
    output.write(reinterpret_cast<const char*>(disk.bytes.data()), disk.bytes.size());
    output.close();
    fat32::Volume reopened;
    assert(!reopened.open(disk.writer().reader));
    assert(!reopened.lookup(reopened.root(), "persist.txt", found));
    assert(!reopened.read(found, 0, bytes.data(), sizeof(data) - 1));
    assert(!std::memcmp(bytes.data(), data, sizeof(data) - 1));
    test_alias_collisions(disk, now);
    {
        Disk buffered{disk.bytes};
        buffered.defer = true;
        auto scratch = std::make_unique<fat32::MutationWorkspace>();
        fat32::Mutator m;
        assert(!m.open(buffered.writer(), *scratch));
        auto parent = m.volume().root();
        fat32::Entry batched;
        assert(!m.create(parent, "batch-test", false, now, batched));
        std::vector<uint8_t> data(65536), result(65536);
        for (size_t i = 0; i < data.size(); ++i)
            data[i] = uint8_t(i ^ (i >> 8));
        const auto sector = buffered.bytes[11] | uint32_t(buffered.bytes[12]) << 8;
        const auto reserved = buffered.bytes[14] | uint32_t(buffered.bytes[15]) << 8;
        const auto fat_sectors = buffered.bytes[36] | uint32_t(buffered.bytes[37]) << 8 |
                                 uint32_t(buffered.bytes[38]) << 16 |
                                 uint32_t(buffered.bytes[39]) << 24;
        buffered.watched_start = uint64_t(reserved) * sector;
        buffered.watched_end =
            buffered.watched_start + uint64_t(buffered.bytes[16]) * fat_sectors * sector;
        buffered.data_fenced = false;
        for (unsigned i = 0; i < 4; ++i)
            assert(m.write(batched, uint64_t(i) * data.size(), data.data(), data.size(), now) ==
                   long(data.size()));
        assert(buffered.metadata_seen);
        buffered.watched_end = 0;
        // Cross multiple coalesced runs from an unaligned offset.
        std::vector<uint8_t> unaligned(170003);
        assert(!m.volume().read(batched, 17, unaligned.data(), unaligned.size()));
        for (size_t i = 0; i < unaligned.size(); ++i)
            assert(unaligned[i] == data[(i + 17) % data.size()]);
        const auto before_sync = buffered.syncs;
        data[0] ^= 0xff;
        assert(m.write(batched, 0, data.data(), data.size(), now) == long(data.size()));
        assert(buffered.syncs == before_sync && !m.sync() && buffered.syncs == before_sync + 1);
        assert(m.write(batched, 0, data.data(), data.size(), now, true) == long(data.size()));
        assert(buffered.syncs == before_sync + 2);
        assert(m.write(batched, 0, data.data(), 1, now) == 1);
        buffered.fence_error = -TU_EIO;
        assert(m.sync() == -TU_EIO && buffered.poisoned && m.close() == -TU_EIO);
    }
    // A late publishing error is sticky and never writes a clean shutdown flag.
    fat32::Mutator failed;
    assert(!failed.open(disk.writer(), *work));
    auto failed_root = failed.volume().root();
    disk.remaining = 1;
    assert(failed.create(failed_root, "failure", true, now, found) == -TU_EIO);
    assert(disk.poisoned && failed.close() == -TU_EIO);
    assert(failed.write(found, 0, data, 1, now) == -TU_EIO);
    std::puts("FAT32 mutation, namespace, persistence and failure tests passed");
}
