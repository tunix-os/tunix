// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fat32.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
using namespace kernel::fat32;

struct Disk {
    std::vector<uint8_t> bytes;
    unsigned calls = 0, fail = 0;

    kernel::partition::Reader reader() {
        return {this, bytes.size() / 512, 512, [](void* p, uint64_t offset, void* out, size_t n) {
                    auto& d = *static_cast<Disk*>(p);
                    assert(offset <= d.bytes.size() && n <= d.bytes.size() - offset);
                    if (++d.calls == d.fail)
                        return false;
                    memcpy(out, d.bytes.data() + offset, n);
                    return true;
                }};
    }
};

uint32_t u32(const uint8_t* p) {
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

void put(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = v >> (8 * i);
}

// Present a real 512-byte FAT geometry without allocating the unused data area.
void test_large_chain() {
    constexpr uint32_t count = (1u << 20) + 9, first = 3, end = first + count;
    constexpr uint32_t fat_sectors = (end + 127) / 128;
    constexpr uint32_t first_data = 1 + fat_sectors, sectors = first_data + count + 1;
    bool loop = false;
    kernel::partition::Reader reader{
        &loop, sectors, 512, [](void* p, uint64_t offset, void* output, size_t bytes) {
            auto* out = static_cast<uint8_t*>(output);
            std::memset(out, 0, bytes);
            if (!offset) {
                assert(bytes == 512);
                out[12] = 2;
                out[13] = out[14] = out[16] = 1;
                out[21] = 0xf8;
                put(out + 32, sectors);
                put(out + 36, fat_sectors);
                put(out + 44, 2);
                out[48] = out[49] = 0xff;
                out[510] = 0x55;
                out[511] = 0xaa;
            } else if (offset < uint64_t(first_data) * 512) {
                assert(bytes == 4 || bytes == 8);
                auto index = (offset - 512) / 4;
                const auto tail = *static_cast<bool*>(p) ? first : 0x0fffffff;
                for (size_t at = 0; at < bytes; at += 4, ++index) {
                    const auto next = index == 0        ? 0x0ffffff8
                                      : index < first   ? 0x0fffffff
                                      : index + 1 < end ? index + 1
                                                        : tail;
                    put(out + at, next);
                }
            } else {
                std::memset(out, 0x5a, bytes);
            }
            return true;
        }};
    Volume volume;
    assert(!volume.open(reader));
    Entry file;
    file.identity = 2;
    file.cluster = first;
    file.size = count * 512;
    uint32_t clusters;
    assert(!volume.validate(file, clusters) && clusters == count);
    kernel::file_pages::Layout layout;
    const auto offset = uint64_t(1u << 20) * 512 + 4096;
    assert(!volume.layout(file, offset / 4096, layout) && layout.count == 1);
    uint8_t value;
    assert(!volume.read(file, file.size - 1, &value, 1) && value == 0x5a);
    loop = true;
    assert(volume.validate(file, clusters) == -TU_EIO);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    test_large_chain();
    std::ifstream file(argv[1], std::ios::binary);
    assert(file);
    Disk disk{{std::istreambuf_iterator<char>(file), {}}};
    Volume volume;
    assert(!volume.open(disk.reader()));
    assert(volume.open(disk.reader()) == -TU_EBUSY);
    Entry hello, alias, longfile, unicode, empty, payload, directory, nested;
    assert(!volume.lookup(volume.root(), "hello.txt", hello));
    char buffer[8192];
    assert(!volume.read(hello, 0, buffer, hello.size));
    assert(std::string(buffer, hello.size) == "Hello from FAT32 on disk!\n");
    assert(!volume.lookup(volume.root(), "Long file name.txt", longfile));
    assert(!volume.lookup(volume.root(), longfile.alias, alias) &&
           alias.identity == longfile.identity);
    assert(!volume.lookup(volume.root(), "caf\xc3\xa9.txt", unicode));
    assert(volume.lookup(volume.root(), "CAF\xc3\x89.TXT", alias) == -TU_ENOENT);
    assert(!volume.lookup(volume.root(), "empty", empty) && !empty.size);
    assert(!volume.read(empty, 0, nullptr, 0));
    assert(volume.read(empty, 0, buffer, 1) == -TU_EINVAL);
    assert(!volume.lookup(volume.root(), "payload.bin", payload));
    for (uint64_t off = 0; off < payload.size;) {
        const auto n = payload.size - off < sizeof(buffer) ? payload.size - off : sizeof(buffer);
        assert(!volume.read(payload, off, buffer, n));
        for (unsigned i = 0; i < n; ++i)
            assert(uint8_t(buffer[i]) == uint8_t((off + i) * 17 + (off + i) / 251));
        off += n;
    }
    assert(volume.read(payload, UINT64_MAX, buffer, 2) == -TU_EINVAL);
    // Exercise the per-open sequential hint, including a backward seek across
    // the deliberately reversed physical cluster chain.
    Volume::ReadCursor hint;
    for (uint64_t off : {uint64_t(0), uint64_t(8192), uint64_t(123), uint64_t(250000)}) {
        assert(!volume.read(payload, off, buffer, sizeof(buffer), &hint));
        for (unsigned i = 0; i < sizeof(buffer); ++i)
            assert(uint8_t(buffer[i]) == uint8_t((off + i) * 17 + (off + i) / 251));
    }
    disk.fail = disk.calls + 1;
    assert(volume.read(payload, 0, buffer, 1, &hint) == -TU_EIO);
    disk.fail = 0;
    assert(!volume.read(payload, 0, buffer, 1, &hint));
    assert(!volume.lookup(volume.root(), "subdir", directory));
    assert(!volume.lookup(directory, "nested.txt", nested));
    assert(volume.read(directory, 0, buffer, 1) == -TU_EISDIR);
    Volume::Cursor cursor;
    assert(!volume.begin(volume.root(), cursor));
    unsigned entries = 0;
    Entry item;
    while (auto result = volume.next(cursor, item)) {
        assert(result == 1);
        ++entries;
    }
    assert(entries == 9);
    assert(!volume.lookup(volume.root(), "snowman \xe2\x98\x83.txt", item));
    assert(!volume.lookup(volume.root(), (std::string(200, 'n') + ".txt").c_str(), item));
    const auto original = disk.bytes;
    const uint64_t fat = (original[14] | unsigned(original[15]) << 8) * 512;
    const uint64_t fat_bytes = uint64_t(u32(original.data() + 36)) * 512;
    const auto root_entry = hello.identity - 2;
    auto fat_link = [&](uint32_t cluster, uint32_t next) {
        for (unsigned copy = 0; copy < original[16]; ++copy)
            put(disk.bytes.data() + fat + copy * fat_bytes + cluster * 4, next);
    };
    // Every read failure propagates; no partially opened volume is published.
    const unsigned open_calls = [&] {
        disk.calls = 0;
        Volume v;
        assert(!v.open(disk.reader()));
        return disk.calls;
    }();
    for (unsigned n = 1; n <= open_calls; ++n) {
        disk.calls = 0;
        disk.fail = n;
        Volume v;
        assert(v.open(disk.reader()) == -TU_EIO);
    }
    disk.fail = 0;
    for (unsigned offset : {11u, 13u, 14u, 16u, 36u, 42u, 44u, 510u}) {
        disk.bytes = original;
        disk.bytes[offset] ^= 1;
        Volume v;
        assert(v.open(disk.reader()) < 0);
    }
    disk.bytes = original;
    fat_link(volume.root().cluster, volume.root().cluster);
    {
        Volume v;
        assert(v.open(disk.reader()) == -TU_EIO);
    }
    disk.bytes = original;
    fat_link(payload.cluster, payload.cluster);
    assert(volume.lookup(volume.root(), "payload.bin", item) == -TU_EIO);
    disk.bytes = original;
    fat_link(payload.cluster, 0x0ffffff7);
    assert(volume.lookup(volume.root(), "payload.bin", item) == -TU_EIO);
    disk.bytes = original;
    fat_link(payload.cluster, 0x0fffffff);
    assert(volume.lookup(volume.root(), "payload.bin", item) == -TU_EIO); // Truncated chain.
    disk.bytes = original;
    put(disk.bytes.data() + fat + fat_bytes + payload.cluster * 4, 0x0fffffff);
    assert(volume.lookup(volume.root(), "payload.bin", item) == -TU_EIO); // Mirror disagreement.
    // Active FAT selection ignores the inactive copy, but rejects invalid index.
    disk.bytes = original;
    disk.bytes[40] = 0x81;
    disk.bytes[6 * 512 + 40] = 0x81;
    put(disk.bytes.data() + fat + payload.cluster * 4, 0x0ffffff7);
    {
        Volume v;
        assert(!v.open(disk.reader()));
        assert(!v.lookup(v.root(), "payload.bin", item));
    }
    disk.bytes = original;
    disk.bytes[40] = 0x82;
    disk.bytes[6 * 512 + 40] = 0x82;
    {
        Volume v;
        assert(v.open(disk.reader()) < 0);
    }
    disk.bytes = original;
    // Corrupt a long name checksum; never silently select a different alias.
    const auto long_offset = longfile.identity - 2;
    assert(disk.bytes[long_offset - 32 + 11] == 0x0f);
    disk.bytes[long_offset - 32 + 13] ^= 1;
    assert(volume.lookup(volume.root(), "Long file name.txt", item) == -TU_EIO);
    disk.bytes = original;
    // Two names that compare equal must not resolve according to directory order.
    memcpy(disk.bytes.data() + empty.identity - 2, disk.bytes.data() + root_entry, 11);
    assert(volume.lookup(volume.root(), "HELLO.TXT", item) == -TU_EIO);
    disk.bytes = original;
    fat_link(1, 0x0ffffff8); // Every EOC encoding retains both clean/error bits.
    {
        Volume v;
        assert(!v.open(disk.reader()));
    }
    disk.bytes = original;
    fat_link(1, 0x07ffffff); // Dirty volume refused, even for read-only admission.
    {
        Volume v;
        assert(v.open(disk.reader()) == -TU_EIO);
    }
    disk.bytes = original;
    // A valid surrogate pair decodes to UTF-8 without normalization.
    disk.bytes[long_offset - 32 + 1] = 0x3d;
    disk.bytes[long_offset - 32 + 2] = 0xd8;
    disk.bytes[long_offset - 32 + 3] = 0x00;
    disk.bytes[long_offset - 32 + 4] = 0xde;
    assert(!volume.lookup(volume.root(), "\xf0\x9f\x98\x80ng file name.txt", item));
    disk.bytes = original;
    // UTF-16 surrogate rejection in a checksummed LFN record.
    disk.bytes[long_offset - 32 + 1] = 0x00;
    disk.bytes[long_offset - 32 + 2] = 0xd8;
    assert(volume.lookup(volume.root(), "Long file name.txt", item) == -TU_EIO);
    puts(
        "PASS: FAT32 standard-tool files, fragmented chains, LFN/aliases, mirror/active FAT and malformed media");
}
