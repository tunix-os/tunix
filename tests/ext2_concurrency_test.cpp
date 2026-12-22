// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_concurrency.hpp>
#include <kernel/ext2_mutation.hpp>
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
using namespace kernel;

struct Disk {
    std::vector<uint8_t> data;
    std::mutex bytes, accounting, domain;
    std::unique_ptr<std::mutex[]> groups;
    std::barrier<> fence{2};
    bool overlap = false, fail = false, poisoned = false, defer = false, metadata = false;
    std::atomic_uint syncs{0};
    std::atomic_bool entered{false};
    uint32_t free_blocks = 0, free_inodes = 0, reserved = 0;

    static uint32_t get(const uint8_t* p) {
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }

    void snapshot_counts() {
        reserved = get(data.data() + 1032);
        free_blocks = get(data.data() + 1036);
        free_inodes = get(data.data() + 1040);
    }

    partition::Writer writer() {
        return {{this, data.size() / 512, 512,
                 [](void* p, uint64_t at, void* out, size_t n) {
                     auto& d = *static_cast<Disk*>(p);
                     std::lock_guard guard(d.bytes);
                     if (at > d.data.size() || n > d.data.size() - at)
                         return false;
                     memcpy(out, d.data.data() + at, n);
                     return true;
                 }},
                this,
                [](void* p, uint64_t at, const void* in, size_t n) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    std::lock_guard guard(d.bytes);
                    if (d.fail)
                        return -TU_EIO;
                    assert(at <= d.data.size() && n <= d.data.size() - at);
                    memcpy(d.data.data() + at, in, n);
                    return 0;
                },
                [](void* p) -> long {
                    auto& d = *static_cast<Disk*>(p);
                    ++d.syncs;
                    if (d.overlap) {
                        d.entered = true;
                        d.fence.arrive_and_wait();
                    }
                    return 0;
                },
                [](void* p, long) { static_cast<Disk*>(p)->poisoned = true; },
                nullptr,
                nullptr,
                defer,
                nullptr,
                metadata};
    }
};

struct Operation {
    Disk& disk;
    ext2::Mutator& owner;
    std::function<void(unsigned)> before_lock;
    ext2::GroupLeases leases;
    ext2::MutationWorkspace workspace;
    ext2::Mutator mutator;

    Operation(Disk& d, ext2::Mutator& parent)
        : disk(d), owner(parent),
          leases(parent.groups(), {this,
                                   [](void* p, unsigned g) {
                                       auto& op = *static_cast<Operation*>(p);
                                       if (op.before_lock)
                                           op.before_lock(g);
                                       op.disk.groups[g].lock();
                                       return 0L;
                                   },
                                   [](void* p, unsigned g) {
                                       static_cast<Operation*>(p)->disk.groups[g].unlock();
                                   }}) {
        auto io = d.writer();
        if (parent.volume().format() == ext2::Format::ext4) {
            // Match a kernel session. A private preparation samples the live
            // transaction under the cache domain, independently of disk I/O.
            io.reader.context = this;
            io.reader.read = [](void* p, uint64_t at, void* data, size_t size) {
                auto& op = *static_cast<Operation*>(p);
                std::lock_guard guard(op.disk.domain);
                return !op.owner.read_live(at, data, size);
            };
        }
        assert(!parent.session(
            mutator, io, workspace,
            {this,
             [](void* p, unsigned g) { return static_cast<Operation*>(p)->leases.require(g); },
             [](void* p, int b, int i, bool reserved) -> long {
                 auto& d = static_cast<Operation*>(p)->disk;
                 std::lock_guard guard(d.accounting);
                 const int64_t blocks = int64_t(d.free_blocks) + b,
                               inodes = int64_t(d.free_inodes) + i;
                 if (blocks < 0 || inodes < 0 || (b < 0 && !reserved && blocks < d.reserved))
                     return -TU_ENOSPC;
                 d.free_blocks = blocks;
                 d.free_inodes = inodes;
                 return 0;
             },
             [](void* p) {
                 auto& d = static_cast<Operation*>(p)->disk;
                 std::lock_guard guard(d.accounting);
                 uint8_t counts[8];
                 for (unsigned i = 0; i < 4; ++i) {
                     counts[i] = d.free_blocks >> (i * 8);
                     counts[i + 4] = d.free_inodes >> (i * 8);
                 }
                 return d.writer().write(&d, 1036, counts, sizeof(counts));
             },
             [](void* p) { static_cast<Operation*>(p)->disk.domain.lock(); },
             [](void* p) { static_cast<Operation*>(p)->disk.domain.unlock(); }}));
    }

    long truncate(ext2::Inode& inode, uint64_t size) {
        for (;;) {
            assert(!leases.begin());
            const auto result = mutator.truncate(inode, size, 1234567891);
            const bool retry = leases.restart();
            leases.release();
            if (!retry)
                return result;
        }
    }

    long write(ext2::Inode& inode, uint64_t offset, const void* data, size_t bytes,
               bool synchronous = false) {
        for (;;) {
            assert(!leases.begin());
            const auto result =
                mutator.write(inode, offset, data, bytes, 1234567890, false, synchronous);
            const bool retry = leases.restart();
            leases.release();
            if (!retry)
                return result;
        }
    }
};

static void journal_writers(Disk& disk, const char* output, const char* mode) {
    auto geometry = std::make_unique<ext2::Workspace>();
    auto workspace = std::make_unique<ext2::MutationWorkspace>();
    ext2::Mutator parent;
    ext4::JournalOptions options;
    if (!strcmp(mode, "journal"))
        options.data = ext4::DataMode::journal;
    else if (!strcmp(mode, "writeback"))
        options.data = ext4::DataMode::writeback;
    else
        assert(!strcmp(mode, "ordered"));
    // Force frequent credit exhaustion during data journaling.
    options.credits = ext2::MutationWorkspace::capacity;
    disk.defer = disk.metadata = true;
    assert(!parent.open(disk.writer(), *geometry, *workspace, ext2::Format::ext4, options));
    disk.groups = std::make_unique<std::mutex[]>(parent.groups());
    const auto block = parent.volume().block_bytes();
    constexpr unsigned count = 8, passes = 128;
    assert(parent.groups() > count);
    ext2::Inode root, files[count];
    assert(!parent.volume().inode(2, root));
    std::unique_ptr<Operation> operations[count];
    std::thread workers[count];
    std::barrier start(count + 1);
    for (unsigned i = 0; i < count; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "stream-%u", i);
        assert(!parent.create(root, name, TU_S_IFREG | 0600, 0, 0, 1, files[i]));
        // Independent allocation groups, shared descriptor and inode pages.
        files[i].allocation_group = i + 1;
        operations[i] = std::make_unique<Operation>(disk, parent);
    }
    for (unsigned i = 0; i < count; ++i)
        workers[i] = std::thread([&, i] {
            std::vector<uint8_t> bytes(block * 4);
            auto& file = files[i];
            for (unsigned j = 0; j < passes; ++j) {
                memset(bytes.data(), i * 17 + j, bytes.size());
                if (j % 8 == 0)
                    start.arrive_and_wait();
                assert(operations[i]->write(file, file.size, bytes.data(), bytes.size(),
                                            j % 31 == 0) == long(bytes.size()));
            }
        });
    for (unsigned j = 0; j < passes; j += 8) {
        start.arrive_and_wait();
        std::lock_guard guard(disk.domain);
        assert(!parent.sync());
    }
    for (auto& thread : workers)
        thread.join();
    assert(!parent.close() && !disk.poisoned);
    ext2::Workspace checked;
    ext2::Volume volume;
    assert(!volume.open(disk.writer().reader, checked, false, ext2::Format::ext4));
    std::vector<uint8_t> bytes(block * 4);
    for (unsigned i = 0; i < count; ++i) {
        ext2::Inode file;
        assert(!volume.inode(files[i].number, file));
        assert(file.size == bytes.size() * passes);
        for (unsigned j = 0; j < passes; ++j) {
            assert(!volume.read(file, j * bytes.size(), bytes.data(), bytes.size()));
            for (auto b : bytes)
                assert(b == uint8_t(i * 17 + j));
        }
    }
    std::ofstream result(output, std::ios::binary);
    result.write(reinterpret_cast<const char*>(disk.data.data()), disk.data.size());
    assert(result.good());
    printf(
        "PASS: ext4 %s %u-byte blocks, parallel allocation groups, packed inodes, concurrent sync\n",
        mode, block);
}

int main(int argc, char** argv) {
    assert(argc == 3 || argc == 4);
    std::ifstream input(argv[1], std::ios::binary);
    Disk disk;
    disk.metadata = argc == 4;
    disk.data.assign(std::istreambuf_iterator<char>(input), {});
    if (argc == 4 && strcmp(argv[3], "buffered")) {
        journal_writers(disk, argv[2], argv[3]);
        return 0;
    }
    // Race the first use of the same distant group. Creation only pays for
    // the two touched pages and a directory of pointers.
    {
        ext2::GroupLocks<std::mutex, 4096> locks;
        assert(locks.prepare(1000001));
        auto* first = locks.get(0);
        std::barrier start(16);
        unsigned visits = 0;
        std::vector<std::thread> workers;
        for (unsigned i = 0; i < 16; ++i)
            workers.emplace_back([&] {
                start.arrive_and_wait();
                for (unsigned n = 0; n < 256; ++n) {
                    auto* last = locks.get(1000000);
                    assert(last && last != first);
                    last->lock();
                    ++visits;
                    locks.unlock(1000000);
                }
            });
        for (auto& t : workers)
            t.join();
        assert(visits == 16 * 256 && locks.get(0) == first);
    }
    auto geometry = std::make_unique<ext2::Workspace>();
    auto workspace = std::make_unique<ext2::MutationWorkspace>();
    ext2::Mutator parent;
    assert(!parent.open(disk.writer(), *geometry, *workspace));
    disk.groups = std::make_unique<std::mutex[]>(parent.groups());
    {
        std::vector<unsigned> held;
        ext2::GroupLeases leases(1200, {&held,
                                        [](void* p, unsigned group) {
                                            auto& held = *static_cast<std::vector<unsigned>*>(p);
                                            assert(held.empty() || held.back() < group);
                                            if (group == 1173)
                                                return -long(TU_ENOMEM);
                                            held.push_back(group);
                                            return 0L;
                                        },
                                        [](void* p, unsigned group) {
                                            auto& held = *static_cast<std::vector<unsigned>*>(p);
                                            assert(!held.empty() && held.back() == group);
                                            held.pop_back();
                                        }});
        assert(!leases.begin());
        for (unsigned group = 1100; group < 1124; ++group) {
            if (leases.require(group)) {
                assert(leases.restart());
                assert(!leases.begin() && !leases.require(group));
            }
        }
        assert(leases.require(1110) == 0 && held.size() == 24);
        assert(leases.require(1024) == -TU_EAGAIN && leases.restart());
        assert(!leases.begin() && held.front() == 1024 && held.size() == 25);
        assert(leases.require(1200) == -TU_EIO);
        assert(leases.require(1173) == -TU_ENOMEM);
        assert(leases.begin() == -TU_ENOMEM && held.empty());
        leases.reset();
        assert(held.empty() && !leases.restart());
    }
    assert(parent.volume().block_bytes() == 1024 && parent.groups() > 1);
    ext2::Inode root, a, b, crossing;
    assert(!parent.volume().inode(2, root));
    assert(!parent.create(root, "concurrent-a", TU_S_IFREG | 0600, 0, 0, 0, a));
    assert(!parent.create(root, "concurrent-b", TU_S_IFREG | 0600, 0, 0, 0, b));
    assert(!parent.create(root, "cross-group", TU_S_IFREG | 0600, 0, 0, 0, crossing));
    uint8_t data[16384];
    memset(data, 0x31, sizeof(data));
    assert(parent.write(crossing, 0, data, 1024, 0) == 1024);
    for (unsigned i = 0; i < 9 * 1024 * 1024 / sizeof(data); ++i)
        assert(parent.write(a, uint64_t(i) * sizeof(data), data, sizeof(data), 0) == sizeof(data));
    assert(parent.write(b, 0, data, 1024, 0) == 1024);
    // The first file exhausts group zero; both inode records still share its
    // table, while their first data blocks now belong to independent groups.
    const auto per_group = Disk::get(disk.data.data() + 1024 + 32);
    assert((a.blocks[0] - 1) / per_group != (b.blocks[0] - 1) / per_group);
    // Free exactly one block in group zero. A two-block write must stage its
    // descriptor, then acquire group one, whose record shares the same page.
    assert(!parent.truncate(crossing, 0, 0));
    crossing.allocation_group = 0;
    disk.snapshot_counts();
    {
        auto allocating = std::make_unique<Operation>(disk, parent);
        auto peer = std::make_unique<Operation>(disk, parent);
        bool interleaved = false;
        allocating->before_lock = [&](unsigned group) {
            if (group != 1 || interleaved)
                return;
            interleaved = true;
            // Complete a real allocation between the page snapshot and lease.
            assert(peer->write(b, b.size, data, 1024) == 1024);
        };
        // Primary descriptor table begins at block two in this 1-KiB image.
        const auto group_one_free = [&] {
            return Disk::get(disk.data.data() + 2048 + 32 + 12) & 0xffff;
        };
        const auto previous = group_one_free();
        assert(allocating->write(crossing, 0, data, 2048) == 2048);
        assert(interleaved && group_one_free() + 2 == previous);
    }
    disk.defer = true;
    auto first = std::make_unique<Operation>(disk, parent);
    auto second = std::make_unique<Operation>(disk, parent);
    assert(!first->leases.begin());
    assert(!first->leases.require(3));
    assert(first->leases.require(1) == -TU_EAGAIN && first->leases.restart());
    assert(!first->leases.begin() && !first->leases.require(1) && !first->leases.require(3));
    first->leases.release();
    // Use fresh lease histories for the overlap proof. Each commit's fence
    // waits for the other: a filesystem-wide or shared table-block lock hangs.
    first.reset();
    first = std::make_unique<Operation>(disk, parent);
    disk.overlap = true;
    std::thread one([&] {
        uint8_t value[1024];
        memset(value, 0xa1, sizeof(value));
        assert(first->write(a, 0, value, sizeof(value), true) == sizeof(value));
    });
    std::thread two([&] {
        uint8_t value[1024];
        memset(value, 0xb2, sizeof(value));
        assert(second->write(b, 0, value, sizeof(value), true) == sizeof(value));
    });
    one.join();
    two.join();
    disk.overlap = false;
    ext2::Inode after;
    assert(!parent.volume().inode(a.number, after) && after.size == a.size);
    assert(!parent.volume().read(after, 0, data, 1024) && data[0] == 0xa1 && data[1023] == 0xa1);
    assert(!parent.volume().inode(b.number, after) && after.size == b.size);
    assert(!parent.volume().read(after, 0, data, 1024) && data[0] == 0xb2 && data[1023] == 0xb2);
    // A flush may only clean the dirty epoch it observed. A later deferred
    // overwrite must still force a fence before subsequent structural edits.
    assert(first->write(a, 0, data, 1024) == 1024);
    disk.entered = false;
    disk.overlap = true;
    std::thread flushing([&] { assert(!parent.sync()); });
    while (!disk.entered.load())
        std::this_thread::yield();
    assert(second->write(b, 0, data, 1024) == 1024);
    disk.fence.arrive_and_wait();
    flushing.join();
    disk.overlap = false;
    const auto fences_before_growth = disk.syncs.load();
    // Exercise allocation deltas, freeing, and preserved neighboring descriptors.
    const auto size_a = a.size, size_b = b.size;
    assert(first->write(a, a.size, data, 1024) == 1024);
    assert(disk.metadata ? disk.syncs.load() == fences_before_growth
                         : disk.syncs.load() >= fences_before_growth + 3);
    assert(second->write(b, b.size, data, 1024) == 1024);
    assert(!first->truncate(a, size_a) && !second->truncate(b, size_b));
    const auto before_refusal = disk.data;
    const auto available = disk.free_blocks;
    disk.free_blocks = disk.reserved;
    assert(second->write(b, b.size, data, 1024) == -TU_ENOSPC);
    assert(disk.data == before_refusal && b.size == size_b && !disk.poisoned);
    disk.free_blocks = available;
    // Sessions report the same mount-wide counters as their owner.
    assert(first->mutator.diagnostics().committed_pages == parent.diagnostics().committed_pages);
    assert(second->mutator.diagnostics().fences == parent.diagnostics().fences);
    first.reset();
    second.reset();
    // Different session objects repeatedly allocate in the same group. The
    // shared windows must remain protected by group admission, not session-local
    // state, and inode publication must preserve both packed records.
    ext2::Inode c, d;
    assert(!parent.volume().inode(2, root));
    assert(!parent.create(root, "windows-c", TU_S_IFREG | 0600, 0, 0, 1234567890, c));
    assert(!parent.create(root, "windows-d", TU_S_IFREG | 0600, 0, 0, 1234567890, d));
    // Choose the untouched last group: earlier rollback/truncate cases have
    // deliberately left tiny holes, which cannot promise contiguous placement.
    c.allocation_group = d.allocation_group = parent.groups() - 1;
    disk.snapshot_counts();
    auto append = [&](ext2::Inode& node, uint8_t value) {
        uint8_t bytes[1024];
        memset(bytes, value, sizeof(bytes));
        for (unsigned i = 0; i < 8; ++i) {
            auto operation = std::make_unique<Operation>(disk, parent);
            assert(operation->write(node, node.size, bytes, sizeof(bytes)) == sizeof(bytes));
        }
    };
    std::thread third([&] { append(c, 0xc3); });
    std::thread fourth([&] { append(d, 0xd4); });
    third.join();
    fourth.join();
    for (unsigned i = 0; i < 8; ++i) {
        assert(!parent.volume().read(c, i * 1024, data, 1024));
        for (unsigned j = 0; j < 1024; ++j)
            assert(data[j] == 0xc3);
        assert(!parent.volume().read(d, i * 1024, data, 1024));
        for (unsigned j = 0; j < 1024; ++j)
            assert(data[j] == 0xd4);
        if (i) {
            assert(c.blocks[i] == c.blocks[i - 1] + 1);
            assert(d.blocks[i] == d.blocks[i - 1] + 1);
        }
    }
    assert(!parent.close());
    std::ofstream output(argv[2], std::ios::binary);
    output.write(reinterpret_cast<const char*>(disk.data.data()), disk.data.size());
    output.close();
    // A failed session poisons its siblings and parent, not just its own copy.
    ext2::Mutator reopened;
    assert(!reopened.open(disk.writer(), *geometry, *workspace));
    disk.snapshot_counts();
    first = std::make_unique<Operation>(disk, reopened);
    second = std::make_unique<Operation>(disk, reopened);
    disk.fail = true;
    assert(first->write(a, 0, data, 1024) == -TU_EIO && disk.poisoned);
    assert(second->write(b, 0, data, 1024) == -TU_EIO && reopened.sync() == -TU_EIO);
    puts(
        "PASS: ext2 independent group commits overlap; packed records, counts, restart and shared poison");
}
