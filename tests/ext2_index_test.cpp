// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>
#include <cassert>
#include <cstring>
#include <fstream>
#include <vector>
#include <memory>
#include <cstdio>
#include <algorithm>
#include <chrono>
#include <thread>
using namespace kernel;

struct Disk {
    std::vector<uint8_t> bytes;
    int remaining = -1;
    bool poisoned = false;
    unsigned syncs = 0;
    uint64_t reads = 0;

    ext2::Writer writer() {
        return {{this, bytes.size() / 512, 512,
                 [](void* p, uint64_t off, void* out, size_t n) {
                     auto& d = *static_cast<Disk*>(p);
                     __atomic_add_fetch(&d.reads, uint64_t(1), __ATOMIC_RELAXED);
                     if (off > d.bytes.size() || n > d.bytes.size() - off)
                         return false;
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
                    std::memcpy(d.bytes.data() + off, in, n);
                    return 0;
                },
                [](void* p) -> long {
                    ++static_cast<Disk*>(p)->syncs;
                    return 0;
                },
                [](void* p, long) { static_cast<Disk*>(p)->poisoned = true; }};
    }
};

static std::string name(unsigned i) {
    return "added-" + std::to_string(i) + std::string(180, 'q');
}

// Independent disk-format offsets used only to corrupt/check the fixture.
static uint32_t get(const Disk& d, uint64_t at) {
    assert(at + 4 <= d.bytes.size());
    return ext2::htree::u32(d.bytes.data() + at);
}

static uint64_t inode_at(const Disk& d, unsigned number) {
    const unsigned block = 1024u << get(d, 1048), per = get(d, 1064);
    const unsigned group = (number - 1) / per, local = (number - 1) % per;
    const unsigned table = get(d, (block == 1024 ? 2 : 1) * block + group * 32 + 8);
    return uint64_t(table) * block + uint64_t(local) * ext2::htree::u16(d.bytes.data() + 1112);
}

static uint32_t mapped(const Disk& d, const ext2::Inode& inode, unsigned n, unsigned bytes) {
    if (n < 12)
        return inode.blocks[n];
    n -= 12;
    if (n < bytes / 4)
        return get(d, uint64_t(inode.blocks[12]) * bytes + n * 4);
    n -= bytes / 4;
    const auto indirect = get(d, uint64_t(inode.blocks[13]) * bytes + (n / (bytes / 4)) * 4);
    return get(d, uint64_t(indirect) * bytes + (n % (bytes / 4)) * 4);
}

static void corruptions(Disk& disk) {
    const unsigned block = 1024u << get(disk, 1048);
    const uint64_t root = uint64_t(get(disk, inode_at(disk, 2) + 40)) * block;
    auto rejected = [&](uint64_t offset, unsigned length, uint32_t value, bool mount) {
        auto original =
            std::vector<uint8_t>(disk.bytes.begin() + offset, disk.bytes.begin() + offset + length);
        for (unsigned i = 0; i < length; ++i)
            disk.bytes[offset + i] = value >> (i * 8);
        auto workspace = std::make_unique<ext2::Workspace>();
        ext2::Volume volume;
        auto result = volume.open(disk.writer().reader, *workspace);
        if (!mount && !result) {
            ext2::Inode node, out;
            assert(!volume.inode(2, node));
            result = volume.lookup(node, "missing", out);
        }
        assert(result < 0 && result != -TU_ENOENT);
        std::copy(original.begin(), original.end(), disk.bytes.begin() + offset);
    };
    rejected(1116, 4, get(disk, 1116) & ~0x10u, true); // Reserved GDT without its feature.
    rejected(1230, 2, 0xffff, true);                   // Impossible reservation count.
    const auto resize = inode_at(disk, 7);
    rejected(resize + 40 + 13 * 4, 4, get(disk, inode_at(disk, 2) + 40),
             true); // Wrong pointer tree.
    rejected(root + 34, 2, 0, false);
    rejected(root + 32, 2, 1, false);
    rejected(root + 30, 1, 2, false);
    rejected(root + 28, 1, 6, false);
    rejected(root + 36, 4, 0, false);
    rejected(root + 36, 4, 0xffffff, false);
    const uint32_t reserve =
        get(disk, 1044) + 1 +
        (((get(disk, 1028) - get(disk, 1044) + get(disk, 1056) - 1) / get(disk, 1056)) * 32 +
         block - 1) /
            block;
    rejected(inode_at(disk, 2) + 40, 4, reserve, true); // Directory cannot alias reserved GDT.
    rejected(inode_at(disk, 2) + 40, 4, get(disk, resize + 40 + 13 * 4), true);
    // Duplicate matching names in a valid hash bucket still fail lookup.
    auto workspace = std::make_unique<ext2::Workspace>();
    ext2::Volume volume;
    assert(!volume.open(disk.writer().reader, *workspace));
    ext2::Inode node;
    assert(!volume.inode(2, node));
    uint32_t leaf = get(disk, root + 36);
    if (disk.bytes[root + 30])
        leaf = get(disk, uint64_t(mapped(disk, node, leaf, block)) * block + 12);
    const uint64_t at = uint64_t(mapped(disk, node, leaf, block)) * block;
    const unsigned first_length = disk.bytes[at + 6],
                   second = ext2::htree::u16(disk.bytes.data() + at + 4);
    assert(first_length == disk.bytes[at + second + 6]);
    const auto saved = disk.bytes;
    std::copy_n(disk.bytes.data() + at + 8, first_length, disk.bytes.data() + at + second + 8);
    std::string name(reinterpret_cast<char*>(disk.bytes.data() + at + 8), first_length);
    ext2::Inode output;
    assert(volume.lookup(node, name.c_str(), output) == -TU_EIO);
    disk.bytes = saved;
}

int main(int argc, char** argv) {
    assert(argc == 3);
    std::ifstream input(argv[1], std::ios::binary);
    Disk disk{{std::istreambuf_iterator<char>(input), {}}};
    corruptions(disk);
    const auto original = disk.bytes;
    auto geometry = std::make_unique<ext2::Workspace>();
    auto work = std::make_unique<ext2::MutationWorkspace>();
    ext2::Mutator writer;
    auto okay = [](long result, const char* what) {
        if (result) {
            fprintf(stderr, "%s: %ld\n", what, result);
            abort();
        }
    };
    okay(writer.open(disk.writer(), *geometry, *work), "open");
    ext2::Inode root, dir, file;
    okay(writer.volume().inode(2, root), "root");
    assert(root.flags & ext2::htree::indexed);
    // Count production reader calls, not host disk I/O. A cold proof visits
    // every leaf; a warm lookup must touch only its routed collision bucket.
    const auto started = disk.reads;
    assert(writer.volume().lookup(root, "absent-v8", file) == -TU_ENOENT);
    const auto cold_reads = disk.reads - started;
    const auto warm_start = disk.reads;
    assert(writer.volume().lookup(root, "absent-v8", file) == -TU_ENOENT);
    const auto warm_reads = disk.reads - warm_start;
    assert(cold_reads > warm_reads * 4);
    auto lookups = [&] {
        ext2::Inode result;
        for (unsigned i = 0; i < 200; ++i) {
            const auto path = "entry-" + std::string(5 - std::to_string(i).size(), '0') +
                              std::to_string(i) + "-" + std::string(70, 'x');
            assert(!writer.volume().lookup(root, path.c_str(), result));
        }
    };
    const auto serial_start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < 4; ++i)
        lookups();
    const auto parallel_start = std::chrono::steady_clock::now();
    std::thread readers[4];
    for (auto& reader : readers)
        reader = std::thread(lookups);
    for (auto& reader : readers)
        reader.join();
    const auto done = std::chrono::steady_clock::now();
    printf(
        "HTree 3000 entries: cold_reads=%llu warm_reads=%llu; 800 lookups serial_us=%lld parallel_us=%lld\n",
        (unsigned long long)cold_reads, (unsigned long long)warm_reads,
        (long long)std::chrono::duration_cast<std::chrono::microseconds>(parallel_start -
                                                                         serial_start)
            .count(),
        (long long)std::chrono::duration_cast<std::chrono::microseconds>(done - parallel_start)
            .count());
    // The fixture was indexed independently by e2fsck. Verify every name.
    for (unsigned i = 0; i < 3000; ++i) {
        char path[256];
        snprintf(path, sizeof(path), "entry-%05u-%s", i, std::string(70, 'x').c_str());
        okay(writer.volume().lookup(root, path, file), "fixture lookup");
    }
    okay(writer.create(root, "new-directory", TU_S_IFDIR | 0755, 0, 0, 0, dir), "mkdir");
    // Revalidate the changed root, then edit only its child directory. Its
    // committed proof must survive child edits and ordinary regular-file data.
    assert(writer.volume().lookup(root, "absent-v8", file) == -TU_ENOENT);
    const auto root_proof = geometry->validated[root.number % 64];
    assert(root_proof);
    for (unsigned i = 0; i < 1800; ++i) {
        okay(writer.create(dir, name(i).c_str(), TU_S_IFREG | 0644, 0, 0, 0, file), "create");
        if (!(i % 300)) {
            printf("created %u\n", i);
            fflush(stdout);
        }
    }
    assert(dir.flags & ext2::htree::indexed);
    if (root.number % 64 != dir.number % 64)
        assert(geometry->validated[root.number % 64] == root_proof);
    assert(writer.write(file, 0, "data", 4, 1) == 4);
    if (root.number % 64 != dir.number % 64)
        assert(geometry->validated[root.number % 64] == root_proof);
    // A failed edit must not publish a staged proof or discard unrelated proof.
    ext2::Inode duplicate;
    assert(writer.create(dir, name(0).c_str(), TU_S_IFREG | 0644, 0, 0, 0, duplicate) ==
           -TU_EEXIST);
    if (root.number % 64 != dir.number % 64)
        assert(geometry->validated[root.number % 64] == root_proof);
    for (unsigned i = 0; i < 1800; ++i)
        okay(writer.volume().lookup(dir, name(i).c_str(), file), "added lookup");
    for (unsigned i = 0; i < 100; ++i) {
        okay(writer.volume().lookup(dir, name(i).c_str(), file), "rename lookup");
        ext2::Inode replaced;
        okay(writer.rename(dir, name(i).c_str(), root, name(i).c_str(), file, replaced, 1),
             "rename");
        // Both parents changed even when neither grew. Their old committed
        // proofs must be withdrawn before the next reader validates new bytes.
        assert(!geometry->validated[dir.number % 64]);
        assert(!geometry->validated[root.number % 64]);
        assert(writer.volume().lookup(dir, name(i).c_str(), file) == -TU_ENOENT);
        okay(writer.volume().lookup(root, name(i).c_str(), file), "renamed lookup");
    }
    for (unsigned i = 100; i < 200; ++i) {
        okay(writer.volume().lookup(dir, name(i).c_str(), file), "unlink lookup");
        okay(writer.unlink(dir, name(i).c_str(), file, false, 1800000000), "unlink");
        okay(writer.drop(file, 1800000000), "drop");
    }
    uint64_t cursor = 0;
    ext2::Entry entry;
    unsigned count = 0;
    for (;;) {
        long r = writer.volume().next(dir, cursor, entry);
        assert(r >= 0);
        if (!r)
            break;
        ++count;
    }
    assert(count == 1602);
    okay(writer.create(dir, "jobserver", TU_S_IFIFO | 0600, 0, 0, 1, file), "indexed FIFO");
    okay(writer.volume().lookup(dir, "jobserver", file), "indexed FIFO lookup");
    assert((file.mode & TU_S_IFMT) == TU_S_IFIFO && !file.size && !file.sectors);
    okay(writer.create(dir, "service.sock", TU_S_IFSOCK | 0660, 1, 2, 1, file),
         "indexed socket inode");
    okay(writer.volume().lookup(dir, "service.sock", file), "indexed socket inode lookup");
    assert(file.mode == (TU_S_IFSOCK | 0660) && !file.size && !file.sectors);
    okay(writer.close(), "close");
    // Reservation bytes and inode 7 are byte-for-byte unchanged by allocation.
    const unsigned block = writer.volume().block_bytes(),
                   descriptors =
                       (get(disk, 1028) - get(disk, 1044) + get(disk, 1056) - 1) / get(disk, 1056);
    const unsigned gdblocks = (descriptors * 32 + block - 1) / block,
                   reserved = ext2::htree::u16(disk.bytes.data() + 1230);
    auto power = [](unsigned n, unsigned b) {
        while (n > 1 && n % b == 0)
            n /= b;
        return n == 1;
    };
    for (unsigned g = 0; g < descriptors; ++g)
        if (!g || power(g, 3) || power(g, 5) || power(g, 7)) {
            const uint64_t begin =
                (get(disk, 1044) + uint64_t(g) * get(disk, 1056) + 1 + gdblocks) * block;
            assert(std::equal(original.begin() + begin,
                              original.begin() + begin + uint64_t(reserved) * block,
                              disk.bytes.begin() + begin));
        }
    const auto resize = inode_at(disk, 7),
               indirect = uint64_t(get(disk, resize + 40 + 13 * 4)) * block;
    assert(std::equal(original.begin() + resize, original.begin() + resize + 128,
                      disk.bytes.begin() + resize));
    assert(std::equal(original.begin() + indirect, original.begin() + indirect + block,
                      disk.bytes.begin() + indirect));
    std::ofstream out(argv[2], std::ios::binary);
    out.write(reinterpret_cast<char*>(disk.bytes.data()), disk.bytes.size());
    out.close();
    ext2::Mutator failed;
    auto failed_geometry = std::make_unique<ext2::Workspace>();
    auto failed_work = std::make_unique<ext2::MutationWorkspace>();
    okay(failed.open(disk.writer(), *failed_geometry, *failed_work), "failure open");
    okay(failed.volume().inode(2, root), "failure root");
    const auto before = root;
    disk.remaining = 1;
    assert(failed.create(root, "failure", TU_S_IFREG | 0644, 0, 0, 1800000000, file) == -TU_EIO);
    assert(disk.poisoned && root.size == before.size && failed.close() == -TU_EIO);
    puts("PASS: imported indexes, conversion, splits, indexed rename/unlink and readdir");
}
