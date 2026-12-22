// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "ext4_disk.hpp"
#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <random>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace kernel;
using namespace kernel::ext2;

unsigned step;

void check(long rc, const char* op) {
    if (rc < 0) {
        fprintf(stderr, "step %u, %s failed (%ld)\n", step, op, rc);
        abort();
    }
}

struct File {
    const char* name;
    Inode inode;
    std::vector<uint8_t> model;

    void verify(const Volume& fs) const {
        assert(model.size() == inode.size);
        Inode live;
        check(fs.inode(inode.number, live), "getattr");
        assert(live.size == inode.size && live.sectors == inode.sectors);
        if (model.empty())
            return;
        std::vector<uint8_t> bytes(model.size());
        check(fs.read(live, 0, bytes.data(), bytes.size()), "read file");
        const auto [p, q] = std::mismatch(model.begin(), model.end(), bytes.begin());
        if (p != model.end()) {
            fprintf(stderr, "step %u, %s byte %td: expected %u, read %u\n", step, name,
                    p - model.begin(), unsigned(*p), unsigned(*q));
            abort();
        }
    }
};

constexpr unsigned now = 1797000000;
constexpr unsigned punch = TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE;
constexpr unsigned zero = TU_FALLOC_FL_ZERO_RANGE;

// Simulate independent appenders sharing the same starting group. The
// fixture formats 1,024 blocks per group. Interleave one page per writer
// so the aggregate locality goals span several groups before actual data
// fills the first. Every stream should still fit the inode extent root.
void streams(Mutator& writer, Workspace& work, Inode& root) {
    const auto& fs = writer.volume();
    std::vector<Inode> streams(24);
    for (unsigned i = 0; i < streams.size(); ++i) {
        char name[32];
        snprintf(name, sizeof(name), "stream-%u", i);
        check(writer.create(root, name, TU_S_IFREG | 0600, 0, 0, now, streams[i]), "stream");
    }
    uint8_t page[4096];
    const unsigned window = 256;
    for (unsigned n = 0; n < 128; ++n) {
        for (unsigned i = 0; i < streams.size(); ++i) {
            auto& file = streams[i];
            memset(page, n + i, sizeof(page));
            assert(writer.write(file, file.size, page, sizeof(page), now, false, false, window) ==
                   long(sizeof(page)));
        }
        check(writer.sync(), "commit streams");
    }
    for (unsigned i = 0; i < streams.size(); ++i) {
        auto& file = streams[i];
        vfs::FileExtents report{0, UINT64_MAX, false};
        check(fs.file_extents(file, report), "extent count");
        assert(report.complete && report.count && report.count <= 4);
        for (unsigned n = 0; n < 128; ++n) {
            check(fs.read(file, uint64_t(n) * sizeof(page), page, sizeof(page)), "stream data");
            for (auto byte : page)
                assert(byte == n + i);
        }
        check(writer.truncate(file, 0, now, 127), "release stream");
    }
    // Stale hints can cover every group. Never reject a valid allocation
    // just because no cursor suggests room for the speculative window.
    for (unsigned i = 0; i < writer.groups(); ++i)
        work.reservations[i].suggest(UINT32_MAX);
    auto& file = streams.front();
    assert(writer.write(file, 0, page, sizeof(page), now, false, false, window) ==
           long(sizeof(page)));
    check(writer.checkpoint(), "stream checkpoint");
    puts("PASS: concurrent locality windows, complete fallback and stream contents");
}

// Compare visibility against an independent byte array, including the period
// before checkpoint, then leave exact bytes for debugfs on the closed volume.
void exercise(Disk& disk, ext4::DataMode mode, unsigned seed) {
    Workspace work;
    auto scratch = std::make_unique<MutationWorkspace>();
    Mutator writer;
    ext4::JournalOptions opts;
    opts.data = mode;
    check(writer.open(disk.writer(), work, *scratch, Format::ext4, opts), "open");
    const auto& fs = writer.volume();
    const auto block = fs.block_bytes();
    Inode root;
    check(fs.inode(2, root), "root");
    if (block == 4096 && mode == ext4::DataMode::ordered)
        streams(writer, work, root);
    File files[]{{"alpha", {}, {}}, {"beta", {}, {}}, {"gamma", {}, {}}};
    for (auto& f : files)
        check(writer.create(root, f.name, TU_S_IFREG | 0600, 0, 0, now, f.inode), "create");
    std::mt19937 random(seed);
    std::vector<uint8_t> payload(16 * block);
    for (step = 1; step <= 4096; ++step) {
        auto& file = files[random() % 3];
        auto& node = file.inode;
        auto& expected = file.model;
        const auto op = random() % 16;
        auto at = size_t(random() % (512 * block));
        if (random() % 2)
            at = (at / block) * block;
        if (op == 1)
            at = expected.size();
        const size_t n = 1 + random() % payload.size();
        const size_t end = at + n;
        const auto before = expected.size();
        const auto stamp = now + step;
        if (op == 0) {
            check(writer.truncate(node, at, stamp, 1 + random() % 128), "truncate");
            expected.resize(at);
        } else if (op < 10) {
            for (unsigned i = 0; i < n; ++i)
                payload[i] = uint8_t(step + i);
            check(writer.write(node, at, payload.data(), n, stamp, false, false, random() % 512),
                  "write");
            expected.resize(std::max(before, end));
            memcpy(expected.data() + at, payload.data(), n);
        } else {
            const unsigned flags[]{
                0, TU_FALLOC_FL_KEEP_SIZE, zero, zero | TU_FALLOC_FL_KEEP_SIZE, punch, punch};
            const auto how = flags[op - 10];
            check(writer.reserve(node, at, n, stamp, 64, how), "allocate");
            if (!(how & TU_FALLOC_FL_KEEP_SIZE))
                expected.resize(std::max(before, end));
            if ((how & (zero | TU_FALLOC_FL_PUNCH_HOLE)) && at < expected.size())
                memset(expected.data() + at, 0, std::min(end, expected.size()) - at);
        }
        assert(expected.size() == node.size);
        if (!(step % 13))
            file.verify(fs);
        if (!(step % 47))
            check(writer.sync(), "sync");
        if (!(step % 223))
            check(writer.checkpoint(), "checkpoint");
    }

    // Allocation that hits ENOSPC must leave the pre-edit inode and all
    // other bytes usable. Reclaiming space must restore forward progress.
    Inode filler;
    check(writer.create(root, "filler", TU_S_IFREG | 0600, 0, 0, now, filler), "create filler");
    unsigned run = 512;
    for (;;) {
        const auto size = filler.size, sectors = filler.sectors;
        auto rc = writer.reserve(filler, size, run * block, now, 64);
        if (rc == -TU_ENOSPC || rc == -TU_E2BIG) {
            assert(size == filler.size && sectors == filler.sectors);
            if (run == 1) {
                assert(rc == -TU_ENOSPC);
                break;
            }
            run /= 2;
        } else {
            check(rc, "fill");
            assert(filler.size == size + run * block && filler.size < disk.size);
        }
    }
    check(writer.truncate(filler, 0, now, 127), "reclaim");
    check(writer.write(filler, 0, payload.data(), block, now), "reuse");
    for (const auto& f : files)
        f.verify(fs);
    check(writer.close(), "close");
    for (const auto& f : files) {
        auto* output = fopen(f.name, "wb");
        assert(output && fwrite(f.model.data(), 1, f.model.size(), output) == f.model.size());
        assert(!fclose(output));
    }
}
}

int main(int argc, char** argv) {
    assert(argc == 4);
    const auto fd = open(argv[1], O_RDWR);
    assert(fd >= 0);
    const size_t bytes = lseek(fd, 0, SEEK_END);
    auto* data =
        static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    assert(data != MAP_FAILED);
    Disk disk{data, bytes};
    const auto mode = !strcmp(argv[2], "ordered")   ? ext4::DataMode::ordered
                      : !strcmp(argv[2], "journal") ? ext4::DataMode::journal
                                                    : ext4::DataMode::writeback;
    exercise(disk, mode, strtoul(argv[3], nullptr, 10));
    assert(!munmap(data, bytes));
    assert(!close(fd));
}
