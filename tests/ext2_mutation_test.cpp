// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>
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
    bool metadata = false;
    std::vector<uint8_t> stable{};
    long fence_error = 0;
    size_t largest_read = 0, largest_write = 0;
    uint64_t deny_begin = 0, deny_end = 0;
    unsigned denied_reads = 0;
    unsigned writes = 0;
    uint64_t watched_offset = UINT64_MAX;
    unsigned order = 0, first_fence = 0, data_write = 0;

    ext2::Writer writer() {
        return {{this, bytes.size() / 512, 512,
                 [](void* p, uint64_t off, void* out, size_t n) {
                     auto& d = *static_cast<Disk*>(p);
                     if (off > d.bytes.size() || n > d.bytes.size() - off)
                         return false;
                     if (off < d.deny_end && off + n > d.deny_begin) {
                         ++d.denied_reads;
                         return false;
                     }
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
                    ++d.writes;
                    if (n > d.largest_write)
                        d.largest_write = n;
                    if (off == d.watched_offset && !d.data_write)
                        d.data_write = ++d.order;
                    std::memcpy(d.bytes.data() + off, in, n);
                    return 0;
                },
                [](void* p) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    ++d.syncs;
                    if (d.watched_offset != UINT64_MAX && !d.fence_error && !d.first_fence)
                        d.first_fence = ++d.order;
                    if (d.metadata && !d.fence_error)
                        d.stable = d.bytes;
                    return d.fence_error;
                },
                [](void* p, long) { static_cast<Disk*>(p)->poisoned = true; },
                nullptr,
                nullptr,
                defer,
                nullptr,
                metadata};
    }
};

// Exercise the filesystem side of canonical-page publication independently of
// VM: the sink writes each admitted layout and checks preparation cancellation.
void canonical_pages(const Disk& initial) {
    struct Sink {
        Disk disk;
        const file_pages::WritePage* pages = nullptr;
        unsigned count = 0, committed = 0, finished = 0;
        bool reject = false;
    } sink{initial};

    auto geometry = std::make_unique<ext2::Workspace>();
    auto workspace = std::make_unique<ext2::MutationWorkspace>();
    auto transport = sink.disk.writer();
    // Ordinary byte callbacks still use Disk; canonical callbacks use its owner.
    // Disk is the first member, so context can be recovered without a registry.
    transport.prepare_pages = [](void* p, const file_pages::WritePage* pages,
                                 unsigned count) -> long {
        auto& sink = *reinterpret_cast<Sink*>(p);
        assert(!sink.pages && count && count <= 18);
        sink.pages = pages;
        sink.count = count;
        for (unsigned i = 0; i < count; ++i) {
            assert(pages[i].layout.valid() && pages[i].valid && pages[i].valid <= 4096);
            for (unsigned at = pages[i].valid; at < 4096; ++at)
                assert(!pages[i].bytes()[at]);
        }
        return sink.reject ? -TU_ENOMEM : 0;
    };
    transport.publish_pages = [](void* p) -> long {
        auto& sink = *reinterpret_cast<Sink*>(p);
        assert(sink.pages);
        for (unsigned i = 0; i < sink.count; ++i) {
            const auto& page = sink.pages[i];
            for (unsigned j = 0; j < page.layout.count; ++j) {
                const auto& e = page.layout.extents[j];
                if (auto error = sink.disk.writer().write(&sink.disk, e.disk,
                                                          page.bytes() + e.offset, e.bytes))
                    return error;
            }
        }
        ++sink.committed;
        return 0;
    };
    transport.finish_pages = [](void* p) {
        auto& sink = *reinterpret_cast<Sink*>(p);
        assert(sink.pages);
        sink.pages = nullptr;
        sink.count = 0;
        ++sink.finished;
    };
    ext2::Mutator writer;
    assert(!writer.open(transport, *geometry, *workspace));
    ext2::Inode root, file;
    assert(!writer.volume().inode(2, root));
    assert(!writer.create(root, "canonical", TU_S_IFREG | 0600, 0, 0, 0, file));
    const auto block = writer.volume().block_bytes();
    std::vector<uint8_t> input(16 * block, 0x73), output(input.size());
    const auto before = sink.disk.bytes;
    sink.reject = true;
    assert(writer.write(file, 17, input.data(), input.size(), 1) == -TU_ENOMEM);
    assert(!sink.pages && !sink.disk.poisoned && sink.disk.bytes == before && !file.size);
    assert(writer.reserve(file, 17, input.size(), 1, 64) == -TU_ENOMEM);
    assert(!sink.pages && !sink.disk.poisoned && sink.disk.bytes == before && !file.size &&
           !file.sectors);
    sink.reject = false;
    assert(writer.write(file, 17, input.data(), input.size(), 1) == long(input.size()));
    assert(!writer.volume().read(file, 17, output.data(), output.size()) && output == input);
    assert(!writer.truncate(file, 19, 2));
    assert(!writer.truncate(file, 3 * 4096, 3));
    uint8_t bytes[64];
    assert(!writer.volume().read(file, 0, bytes, sizeof(bytes)));
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        assert(bytes[i] == (i == 17 || i == 18 ? 0x73 : 0));
    assert(writer.reserve(file, 4096, 4096, 4, 64) == 4096);
    auto writes = sink.disk.writes;
    assert(writer.reserve(file, 4096, 4096, 5, 64) == 4096);
    assert(sink.disk.writes == writes && file.size == 3 * 4096);
    assert(sink.committed >= 3 && sink.finished == sink.committed + 2 && !sink.pages);
    assert(!writer.close());
}

int main(int argc, char** argv) {
    assert(argc == 3);
    std::ifstream input(argv[1], std::ios::binary);
    Disk disk{{std::istreambuf_iterator<char>(input), {}}};
    assert(disk.bytes.size() >= 64 * 1024 * 1024);
    canonical_pages(disk);
    auto geometry = std::make_unique<ext2::Workspace>();
    auto work = std::make_unique<ext2::MutationWorkspace>();
    ext2::Mutator writer;
    assert(!writer.open(disk.writer(), *geometry, *work) && disk.syncs == 1);
    assert(disk.bytes[1024 + 58] == 0);
    ext2::Inode root, file;
    assert(!writer.volume().inode(2, root));
    assert(!writer.volume().lookup(root, "empty", file));
    const uint64_t block = writer.volume().block_bytes(), n = block / 4;
    // Alternating small writes must preserve each file's placement window across
    // separate calls. Disabling hints demonstrates the same bytes with fragmented
    // placement; neither policy allocates blocks beyond the requested write.
    for (unsigned window : {0u, 64u, 256u, 1024u}) {
        ext2::Inode a, b;
        assert(!writer.create(root, "window-a", TU_S_IFREG | 0600, 0, 0, 0, a));
        assert(!writer.create(root, "window-b", TU_S_IFREG | 0600, 0, 0, 0, b));
        std::vector<uint8_t> content(block, 0x79), readback(block);
        for (unsigned i = 0; i < 8; ++i) {
            assert(writer.write(a, a.size, content.data(), block, 1, false, false, window) ==
                   long(block));
            assert(writer.write(b, b.size, content.data(), block, 1, false, false, window) ==
                   long(block));
        }
        unsigned gaps = 0;
        for (unsigned i = 1; i < 8; ++i)
            gaps += a.blocks[i] != a.blocks[i - 1] + 1;
        assert(window ? gaps == 0 : gaps > 0);
        assert(a.sectors == 8 * block / 512 && b.sectors == a.sectors);
        for (unsigned i = 0; i < 8; ++i) {
            assert(!writer.volume().read(a, i * block, readback.data(), block) &&
                   readback == content);
            assert(!writer.volume().read(b, i * block, readback.data(), block) &&
                   readback == content);
        }
        assert(writer.write(a, 0, content.data(), block, 1, false, false, 4096 * 8 + 1) ==
               -TU_EINVAL);
        printf("allocation window=%u interleaved file discontinuities=%u\n", window, gaps);
        assert(!writer.unlink(root, "window-a", a, false, 2) && !writer.drop(a, 2));
        assert(!writer.unlink(root, "window-b", b, false, 2) && !writer.drop(b, 2));
    }
    // An unaligned maximum write spans seventeen blocks and an indirect-tree
    // transition. The unused prefix/suffix must remain zero, with no leaked run.
    {
        ext2::Inode unaligned;
        assert(!writer.create(root, "unaligned-run", TU_S_IFREG | 0600, 0, 0, 0, unaligned));
        std::vector<uint8_t> bytes(16 * block, 0x91), result(bytes.size());
        assert(writer.write(unaligned, 1, bytes.data(), bytes.size(), 1) == long(bytes.size()));
        assert(!writer.volume().read(unaligned, 1, result.data(), result.size()) &&
               bytes == result);
        uint8_t zero = 1;
        assert(!writer.volume().read(unaligned, 0, &zero, 1) && !zero);
        assert(unaligned.sectors == 18 * block / 512); // 17 data + one indirect.
        assert(!writer.unlink(root, "unaligned-run", unaligned, false, 2));
        assert(!writer.drop(unaligned, 2));
    }
    // Same workload at one-block and batched retirement: compare actual media
    // fences, not a wall-clock threshold. Both paths must reclaim every sector.
    unsigned reclamation_fences[3]{};
    std::vector<uint8_t> payload(16 * block, 0x5a);
    for (unsigned mode = 0; mode < 3; ++mode) {
        ext2::Inode reclaim;
        const char* name = mode ? "batch-reclaim" : "single-reclaim";
        assert(!writer.create(root, name, TU_S_IFREG | 0600, 0, 0, 0, reclaim));
        for (unsigned chunk = 0; chunk < 16; ++chunk)
            assert(writer.write(reclaim, reclaim.size, payload.data(), payload.size(), 1) ==
                   long(payload.size()));
        const auto before = disk.syncs;
        assert(!writer.truncate(reclaim, 0, 2, mode == 2 ? 4096 : mode ? 48 : 1));
        reclamation_fences[mode] = disk.syncs - before;
        assert(!reclaim.size && !reclaim.sectors);
        assert(!writer.unlink(root, name, reclaim, false, 3));
        assert(!writer.drop(reclaim, 3));
    }
    assert(reclamation_fences[1] * 8 < reclamation_fences[0]);
    assert(reclamation_fences[2] < reclamation_fences[1]);
    printf("reclaim 256 blocks: single fences=%u batched fences=%u\n", reclamation_fences[0],
           reclamation_fences[1]);
    const uint64_t offsets[] = {0, 12 * block + 17, (12 + n) * block + 29,
                                (12 + n + n * n) * block + 41};
    const uint8_t pattern[7] = {1, 3, 5, 7, 9, 11, 13};
    for (auto offset : offsets) {
        const auto before_sync = disk.syncs;
        assert(writer.write(file, offset, pattern, sizeof(pattern), 1234567890) == sizeof(pattern));
        assert(disk.syncs == before_sync + 2); // New blocks precede their reachability metadata.
        uint8_t result[7];
        assert(!writer.volume().read(file, offset, result, sizeof(result)) &&
               !std::memcmp(result, pattern, sizeof(result)));
    }
    uint8_t holes[37];
    assert(!writer.volume().read(file, block + 37, holes, sizeof(holes)));
    for (auto byte : holes)
        assert(!byte);
    assert(!writer.truncate(file, 3, 1234567891));
    assert(file.size == 3 && file.sectors == block / 512);
    assert(!writer.truncate(file, 100, 1234567892));
    uint8_t zero[97];
    assert(!writer.volume().read(file, 3, zero, sizeof(zero)));
    for (auto byte : zero)
        assert(!byte);
    ext2::Inode directory, nested, fresh, victim, moved;
    assert(
        !writer.create(root, "created-dir", TU_S_IFDIR | 02750, 1001, 3001, 1234567892, directory));
    assert(!writer.create(directory, "nested", TU_S_IFDIR | 0755, 1001, 3001, 1234567892, nested));
    assert(
        !writer.create(directory, "new-file", TU_S_IFREG | 0640, 70000, 80000, 1234567892, fresh));
    assert(writer.write(fresh, 17, pattern, sizeof(pattern), 1234567892) == sizeof(pattern));
    assert(!writer.link(directory, "alias", fresh, 1234567892) && fresh.links == 2);
    const auto saved_bytes = disk.bytes;
    ext2::Inode ignored;
    assert(writer.create(directory, "alias", TU_S_IFREG | 0600, 1, 1, 0, ignored) == -TU_EEXIST);
    assert(disk.bytes == saved_bytes); // Allocation preparation did not escape.
    assert(!writer.unlink(directory, "new-file", fresh, false, 1234567892) && fresh.links == 1);
    assert(!writer.create(nested, "victim", TU_S_IFREG | 0600, 0, 0, 1234567892, victim));
    assert(!writer.rename(directory, "alias", nested, "victim", fresh, moved, 1234567892));
    assert(moved.number == victim.number && !moved.links && !writer.drop(moved, 1234567892));
    assert(writer.unlink(directory, "nested", nested, true, 1234567892) == -TU_ENOTEMPTY);
    assert(writer.rename(root, "created-dir", nested, "cycle", directory, moved, 0) == -TU_EINVAL);
    assert(!writer.rename(directory, "nested", root, "moved-dir", nested, moved, 1234567892));
    ext2::Inode parent;
    assert(!writer.volume().lookup(nested, "..", parent) && parent.number == root.number);
    assert(!writer.unlink(nested, "victim", fresh, false, 1234567892) && !fresh.links);
    assert(!writer.drop(fresh, 1234567892));
    assert(!writer.unlink(root, "moved-dir", nested, true, 1234567892) &&
           !writer.drop(nested, 1234567892));
    assert(!writer.unlink(root, "created-dir", directory, true, 1234567892) &&
           !writer.drop(directory, 1234567892));
    assert(
        !writer.create(root, "short-symlink", TU_S_IFLNK | 0777, 1, 2, 1234567892, fresh, "hello"));
    assert(fresh.fast_link && fresh.size == 5);
    assert(!writer.create(root, "named-pipe", TU_S_IFIFO | 0640, 1, 2, 1, fresh));
    assert(!writer.volume().lookup(root, "named-pipe", fresh));
    assert(fresh.mode == (TU_S_IFIFO | 0640) && !fresh.size && !fresh.sectors);
    assert(!writer.create(root, "service.sock", TU_S_IFSOCK | 0660, 1, 2, 1, fresh));
    assert(!writer.volume().lookup(root, "service.sock", fresh));
    assert(fresh.mode == (TU_S_IFSOCK | 0660) && !fresh.size && !fresh.sectors);
    char target[200];
    std::memset(target, 'a', sizeof(target));
    target[sizeof(target) - 1] = 0;
    assert(
        !writer.create(root, "long-symlink", TU_S_IFLNK | 0777, 1, 2, 1234567892, fresh, target));
    char link[200]{};
    assert(!writer.volume().read(fresh, 0, link, fresh.size) && !std::strcmp(target, link));
    assert(!writer.metadata(file, TU_S_IFREG | 0640, 70000, 80000, 1234567892, 1234567892,
                            1234567892));
    for (unsigned i = 0; i < 80; ++i) {
        char name[240];
        std::memset(name, 'z', sizeof(name));
        name[0] = 'A' + i / 26;
        name[1] = 'a' + i % 26;
        name[239] = 0;
        assert(!writer.create(root, name, TU_S_IFREG | 0600, 0, 0, 1234567892, fresh));
    }
    ext2::Inode protected_file, inherited, inherited_directory;
    assert(!writer.volume().lookup(root, "acl", protected_file));
    auto acl = protected_file.access;
    assert(acl.count > 3 && acl.valid());
    acl.chmod(0670);
    assert(!writer.acl(protected_file, false, acl, 1234567893));
    assert(protected_file.xattr && (protected_file.mode & 0777) == 0670);
    ext2::Inode reloaded;
    assert(!writer.volume().inode(protected_file.number, reloaded) &&
           reloaded.access.matches_mode(0670));
    assert(!writer.metadata(protected_file, TU_S_IFREG | 0640, 2000, 3000, 0, 0, 1234567894));
    assert(!writer.volume().inode(protected_file.number, reloaded) &&
           reloaded.access.matches_mode(0640));
    assert(!writer.volume().lookup(root, "sub", directory));
    auto defaults = acl;
    assert(!defaults.chmod(0750));
    assert(!writer.acl(directory, true, defaults, 1234567894));
    assert(!writer.create(directory, "inherit-file", TU_S_IFREG | 0666, 1001, 3001, 1234567894,
                          inherited, nullptr, 0777));
    assert((inherited.mode & 0777) == 0640 && inherited.access.count == defaults.count);
    assert(!writer.create(directory, "inherit-dir", TU_S_IFDIR | 0777, 1001, 3001, 1234567894,
                          inherited_directory, nullptr, 0777));
    assert((inherited_directory.mode & 0777) == 0750 &&
           inherited_directory.defaults.count == defaults.count);
    assert(!writer.volume().inode(inherited_directory.number, reloaded) &&
           reloaded.defaults.valid() && reloaded.defaults.count == defaults.count);
    auto invalid = acl;
    auto* invalid_entries = invalid.edit();
    assert(invalid_entries);
    invalid_entries[0].permissions = 8;
    const auto before_acl = disk.bytes;
    assert(writer.acl(protected_file, false, invalid, 0) == -TU_EINVAL && disk.bytes == before_acl);
    // Simulate a legal shared external block produced by another ext2 writer.
    assert(!writer.create(root, "acl-shared", protected_file.mode, 2000, 3000, 0, fresh));
    auto get32 = [&](size_t at) {
        uint32_t v = 0;
        for (unsigned i = 0; i < 4; ++i)
            v |= uint32_t(disk.bytes[at + i]) << (8 * i);
        return v;
    };
    auto put32 = [&](size_t at, uint32_t v) {
        for (unsigned i = 0; i < 4; ++i)
            disk.bytes[at + i] = uint8_t(v >> (8 * i));
    };
    const auto per_group = get32(1024 + 40);
    const auto group = (fresh.number - 1) / per_group, index = (fresh.number - 1) % per_group;
    const auto table = get32((block == 1024 ? 2 : 1) * block + group * 32 + 8);
    const auto inode_bytes = uint16_t(disk.bytes[1024 + 88]) | uint16_t(disk.bytes[1024 + 89]) << 8;
    const auto location = uint64_t(table) * block + uint64_t(index) * inode_bytes;
    const auto shared = protected_file.xattr;
    put32(location + 104, shared);
    put32(location + 28, block / 512);
    put32(uint64_t(shared) * block + 4, 2);
    assert(!writer.volume().inode(fresh.number, fresh) && fresh.xattr == shared);
    acl.chmod(0600);
    assert(!writer.acl(protected_file, false, acl, 1234567895) && protected_file.xattr != shared);
    assert(get32(uint64_t(shared) * block + 4) == 1);
    assert(!writer.volume().inode(fresh.number, reloaded) && reloaded.access.matches_mode(0640));
    assert(!writer.acl(protected_file, false, {}, 1234567895) && !protected_file.access.count);
    assert(!writer.acl(directory, true, {}, 1234567895) && !directory.defaults.count);
    ext2::Inode wide_file;
    assert(!writer.create(root, "acl-wide", TU_S_IFREG | 0600, 2000, 3000, 0, wide_file));
    kernel::security::PosixAcl wide_acl;
    const unsigned named_entries = 80;
    auto* wide = wide_acl.prepare(named_entries + 4);
    assert(wide);
    wide[0] = {UINT32_MAX, 1, 6};
    for (unsigned i = 0; i < named_entries; ++i)
        wide[i + 1] = {40000 + i, 2, 4};
    wide[named_entries + 1] = {UINT32_MAX, 4, 0};
    wide[named_entries + 2] = {UINT32_MAX, 16, 4};
    wide[named_entries + 3] = {UINT32_MAX, 32, 0};
    assert(!writer.acl(wide_file, false, wide_acl, 0));
    assert(!writer.volume().inode(wide_file.number, reloaded) && reloaded.access.count == 84 &&
           reloaded.access.entries()[named_entries].id == 40079 &&
           reloaded.access.matches_mode(0640));
    assert(!writer.close() && !disk.poisoned && disk.bytes[1024 + 58] == 1);
    std::ofstream output(argv[2], std::ios::binary);
    output.write(reinterpret_cast<const char*>(disk.bytes.data()), disk.bytes.size());
    output.close();
    // Reused transaction RAM is deliberately nonzero. Full fresh allocations
    // must be completely replaced; a later partial allocation must clear its gap.
    {
        Disk proof{disk.bytes};
        auto geo = std::make_unique<ext2::Workspace>();
        auto scratch = std::make_unique<ext2::MutationWorkspace>();
        ext2::Mutator m;
        assert(!m.open(proof.writer(), *geo, *scratch));
        ext2::Inode parent, file;
        assert(!m.volume().inode(2, parent));
        assert(!m.create(parent, "initialization-proof", TU_S_IFREG | 0600, 0, 0, 1, file));
        std::memset(scratch->storage, 0xa7, sizeof(scratch->storage));
        std::vector<uint8_t> expected(16 * block, 0x53);
        assert(m.write(file, 0, expected.data(), expected.size(), 2) == long(expected.size()));
        uint64_t record;
        size_t record_bytes;
        assert(!m.volume().inode_storage(file.number, record, record_bytes));
        const auto before = proof.bytes;
        proof.deny_begin = record;
        proof.deny_end = record + record_bytes;
        assert(m.write(file, expected.size(), expected.data(), block, 3) == -TU_EIO);
        assert(proof.bytes == before && file.size == expected.size() && !proof.poisoned);
        proof.deny_begin = proof.deny_end = 0;
        std::memset(scratch->storage, 0xa7, sizeof(scratch->storage));
        const uint8_t tail = 0x91;
        const auto end = expected.size();
        assert(m.write(file, end + 123, &tail, 1, 3) == 1);
        expected.resize(end + 124, 0);
        expected.back() = tail;
        std::vector<uint8_t> actual(expected.size());
        assert(!m.volume().read(file, 0, actual.data(), actual.size()) && actual == expected);
        assert(!m.close() && !proof.poisoned);
    }
    // Buffered structural edits change live bytes, not the stable snapshot.
    // A complete explicit sync must include allocation, links and inode size.
    {
        Disk buffered{disk.bytes};
        buffered.defer = buffered.metadata = true;
        auto geo = std::make_unique<ext2::Workspace>();
        auto scratch = std::make_unique<ext2::MutationWorkspace>();
        ext2::Mutator m;
        assert(!m.open(buffered.writer(), *geo, *scratch));
        const auto before_strip = buffered.syncs;
        ext2::Inode parent, file, victim;
        assert(!m.volume().inode(2, parent));
        assert(!m.create(parent, "buffered", TU_S_IFREG | 06755, 0, 0, 1, file));
        std::vector<uint8_t> payload(16 * block, 0x53), readback(payload.size());
        assert(m.write(file, 0, payload.data(), payload.size(), 2) == long(payload.size()));
        assert(!(file.mode & 06000));
        // Privilege removal is the one early fence. Neither new data nor
        // file length may be published with the prior executable's set-ID bits.
        const auto initial = buffered.stable;
        const auto fences = buffered.syncs;
        assert(fences == before_strip + 1);
        uint64_t stable_offset;
        size_t stable_length;
        assert(!m.volume().inode_storage(file.number, stable_offset, stable_length));
        assert(!(ext2::htree::u16(initial.data() + stable_offset) & 06000));
        assert(!ext2::htree::u32(initial.data() + stable_offset + 4));
        assert(!m.volume().read(file, 0, readback.data(), readback.size()) && readback == payload);
        assert(buffered.largest_write >= 4096); // Adjacent sub-page data is published together.
        // Refuse old-data reads: a complete existing block must still overwrite.
        buffered.deny_begin = uint64_t(file.blocks[0]) * block;
        buffered.deny_end = buffered.deny_begin + block;
        assert(m.write(file, 0, payload.data(), block, 2) == long(block));
        assert(!buffered.denied_reads);
        const auto before_partial = buffered.bytes;
        assert(m.write(file, 1, payload.data(), block - 2, 2) == -TU_EIO);
        assert(buffered.denied_reads && buffered.bytes == before_partial && !buffered.poisoned);
        // A metadata preparation failure after staging complete replacement data
        // must not expose that data or advance the caller's inode.
        uint64_t inode_offset;
        size_t inode_bytes;
        assert(!m.volume().inode_storage(file.number, inode_offset, inode_bytes));
        buffered.deny_begin = inode_offset;
        buffered.deny_end = inode_offset + inode_bytes;
        payload[0] ^= 0xff;
        assert(m.write(file, 0, payload.data(), block, 2) == -TU_EIO);
        assert(buffered.bytes == before_partial && !buffered.poisoned);
        payload[0] ^= 0xff;
        buffered.deny_begin = buffered.deny_end = 0;

        assert(!m.rename(parent, "buffered", parent, "buffered-renamed", file, victim, 3));
        assert(buffered.syncs == fences && buffered.stable == initial);
        assert(!m.sync() && buffered.syncs == fences + 1 && buffered.stable == buffered.bytes);
        // A separate volume reads the persisted namespace and allocation tree.
        Disk persisted{buffered.stable};
        // Volume admission rejects mounted/unclean media. Only this isolated
        // parser copy is marked clean to inspect a synchronized live snapshot.
        assert(persisted.bytes[1024 + 58] == 0);
        persisted.bytes[1024 + 58] = 1;
        auto persisted_geometry = std::make_unique<ext2::Workspace>();
        ext2::Volume volume;
        assert(!volume.open(persisted.writer().reader, *persisted_geometry));
        ext2::Inode root, found;
        assert(!volume.inode(2, root) && !volume.lookup(root, "buffered-renamed", found));
        assert(found.size == payload.size());
        assert(!volume.read(found, 0, readback.data(), readback.size()) && readback == payload);
        assert(m.write(file, 0, payload.data(), block, 4, false, true) == long(block));
        assert(buffered.syncs == fences + 2);
        assert(!m.truncate(file, block, 1700000005));
        assert(!m.unlink(parent, "buffered-renamed", file, false, 1700000006) &&
               !m.drop(file, 1700000006));
        assert(buffered.syncs == fences + 2);
        assert(!m.close() && buffered.stable == buffered.bytes);
        std::ofstream saved(std::string(argv[2]) + ".buffered", std::ios::binary);
        saved.write(reinterpret_cast<const char*>(buffered.stable.data()), buffered.stable.size());
        // Delayed synchronization failure poisons subsequent writes and close.
        Disk failed{disk.bytes};
        failed.defer = failed.metadata = true;
        ext2::Mutator bad;
        auto badgeo = std::make_unique<ext2::Workspace>();
        auto badwork = std::make_unique<ext2::MutationWorkspace>();
        assert(!bad.open(failed.writer(), *badgeo, *badwork));
        assert(!bad.volume().inode(2, root));
        assert(!bad.create(root, "deferred-failure", TU_S_IFREG | 0600, 0, 0, 1, found));
        failed.fence_error = -TU_EIO;
        assert(bad.sync() == -TU_EIO && failed.poisoned && bad.close() == -TU_EIO);
        assert(bad.write(found, 0, payload.data(), block, 2) == -TU_EIO);
        puts("PASS: buffered ext2 metadata, stable sync snapshot and delayed errors");
    }
    // Batched allocation, deferred overwrite, explicit sync and delayed errors.
    {
        Disk buffered{disk.bytes};
        buffered.defer = true;
        auto geo = std::make_unique<ext2::Workspace>();
        auto scratch = std::make_unique<ext2::MutationWorkspace>();
        ext2::Mutator m;
        assert(!m.open(buffered.writer(), *geo, *scratch));
        ext2::Inode parent, batched;
        assert(!m.volume().inode(2, parent));
        assert(!m.create(parent, "batch-test", TU_S_IFREG | 0644, 0, 0, 1, batched));
        std::vector<uint8_t> data(16 * block), result(data.size());
        for (size_t i = 0; i < data.size(); ++i)
            data[i] = uint8_t(i ^ (i >> 8));
        const auto read32 = [&](size_t offset) {
            return uint32_t(buffered.bytes[offset]) | uint32_t(buffered.bytes[offset + 1]) << 8 |
                   uint32_t(buffered.bytes[offset + 2]) << 16 |
                   uint32_t(buffered.bytes[offset + 3]) << 24;
        };
        const auto per_group = read32(1024 + 40);
        const auto inode_size =
            unsigned(buffered.bytes[1024 + 88]) | unsigned(buffered.bytes[1024 + 89]) << 8;
        const auto inode_block = geo->groups[(batched.number - 1) / per_group].table +
                                 uint64_t((batched.number - 1) % per_group) * inode_size / block;
        buffered.watched_offset = inode_block * block;
        auto before_sync = buffered.syncs;
        const auto before_groups = m.diagnostics().allocation_groups;
        assert(m.write(batched, 0, data.data(), data.size(), 2) == long(data.size()));
        assert(buffered.first_fence && buffered.data_write > buffered.first_fence);
        const auto groups = m.diagnostics().allocation_groups - before_groups;
        assert(groups <= 3); // One data run plus its indirect block, not 17 bitmap passes.
        printf("16-block write allocation group scans=%llu\n", (unsigned long long)groups);
        buffered.watched_offset = UINT64_MAX;
        buffered.first_fence = buffered.data_write = buffered.order = 0;
        assert(buffered.syncs ==
               before_sync + 2); // Two fences for sixteen data blocks, not per block.
        const auto scanned = m.diagnostics().allocation_bits;
        assert(m.write(batched, data.size(), data.data(), data.size(), 3) == long(data.size()));
        assert(m.diagnostics().allocation_bits - scanned < 1024);
        buffered.largest_read = 0;
        assert(!m.volume().read(batched, 0, result.data(), result.size()) && result == data);
        assert(buffered.largest_read > block); // Real contiguous backend read, not just cache hits.
        before_sync = buffered.syncs;
        data[0] ^= 0xff;
        assert(m.write(batched, 0, data.data(), data.size(), 4) == long(data.size()));
        assert(buffered.syncs == before_sync && !m.sync() && buffered.syncs == before_sync + 1);
        before_sync = buffered.syncs;
        assert(m.write(batched, 0, data.data(), data.size(), 5, false, true) == long(data.size()));
        assert(buffered.syncs == before_sync + 1);
        assert(!m.metadata(batched, batched.mode | 06000, 0, 0, 1, 1, 6));
        before_sync = buffered.syncs;
        buffered.watched_offset = uint64_t(batched.blocks[0]) * block;
        assert(m.write(batched, 0, data.data(), 1, 7) == 1);
        assert(!(batched.mode & 06000) && buffered.syncs > before_sync);
        assert(buffered.first_fence && buffered.data_write > buffered.first_fence);
        buffered.fence_error = -TU_EIO;
        assert(m.sync() == -TU_EIO && buffered.poisoned && m.close() == -TU_EIO);
        assert(m.write(batched, 0, data.data(), 1, 8) == -TU_EIO);
    }
    // Exhaust real free space, including a failed multi-block preparation whose
    // allocated prefix must not escape. A one-block retry consumes the remainder.
    {
        Disk full{disk.bytes};
        auto geo = std::make_unique<ext2::Workspace>();
        auto scratch = std::make_unique<ext2::MutationWorkspace>();
        ext2::Mutator m;
        ext2::Inode parent, node;
        assert(!m.open(full.writer(), *geo, *scratch) && !m.volume().inode(2, parent));
        assert(!m.create(parent, "disk-full", TU_S_IFREG | 0600, 0, 0, 1, node));
        std::vector<uint8_t> data(16 * block, 0xa7);
        size_t amount = data.size();
        for (;;) {
            const auto old = node;
            const auto writes = full.writes;
            const auto result = m.write(node, node.size, data.data(), amount, 2);
            if (result == -TU_ENOSPC) {
                assert(m.reserve(node, node.size, amount, 2, 64) == -TU_ENOSPC);
                assert(full.writes == writes && !full.poisoned && node.size == old.size &&
                       node.sectors == old.sectors &&
                       !std::memcmp(node.blocks, old.blocks, sizeof(node.blocks)));
                if (amount == block)
                    break;
                amount = block;
            } else
                assert(result == long(amount));
        }
        assert(!m.close());
        std::ofstream image(std::string(argv[2]) + ".full", std::ios::binary);
        image.write(reinterpret_cast<const char*>(full.bytes.data()), full.bytes.size());
    }
    // Late publication failure must not masquerade as a successful rollback.
    ext2::Mutator failed;
    assert(!failed.open(disk.writer(), *geometry, *work));
    const auto before = file;
    disk.remaining = 1;
    assert(failed.write(file, 12 * block, pattern, sizeof(pattern), 1234567893) == -TU_EIO);
    assert(disk.poisoned && file.size == before.size && failed.close() == -TU_EIO);
    assert(failed.write(file, 0, pattern, sizeof(pattern), 0) == -TU_EIO);
    std::puts(
        "PASS: ext2 allocation, direct/triple-indirect sparse writes, truncate and failed-publication containment");
}
