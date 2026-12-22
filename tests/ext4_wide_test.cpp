// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise real high block addresses without mapping a multi-terabyte file into
// the sanitizer address space. Only ever operate on the sparse test fixture.
#include <kernel/ext2_mutation.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

using namespace kernel;

struct Media {
    int fd;
    uint64_t bytes;
    bool cut = false, committed = false, failed = false;

    partition::Writer writer() {
        return {{this, bytes / 512, 512,
                 [](void* p, uint64_t offset, void* buffer, size_t n) {
                     auto& m = *static_cast<Media*>(p);
                     assert(offset <= m.bytes && n <= m.bytes - offset);
                     return pread(m.fd, buffer, n, offset) == ssize_t(n);
                 }},
                this,
                [](void* p, uint64_t offset, const void* buffer, size_t n) -> long {
                    auto& m = *static_cast<Media*>(p);
                    assert(!m.failed && offset <= m.bytes && n <= m.bytes - offset);
                    assert(pwrite(m.fd, buffer, n, offset) == ssize_t(n));
                    if (m.cut && n >= 8 && !memcmp(buffer, "\xc0\x3b\x39\x98\0\0\0\2", 8))
                        m.committed = true;
                    return 0;
                },
                [](void* p) -> long {
                    auto& m = *static_cast<Media*>(p);
                    assert(!m.failed && !fdatasync(m.fd));
                    // The commit reached stable storage but its completion was
                    // lost. No checkpoint writes may follow that uncertain I/O.
                    return m.committed ? -TU_EIO : 0;
                },
                [](void* p, long e) {
                    assert(e == -TU_EIO);
                    static_cast<Media*>(p)->failed = true;
                },
                nullptr,
                nullptr,
                true,
                nullptr,
                true};
    }
};

int main(int argc, char** argv) {
    assert(argc == 3);
    const auto fd = open(argv[1], O_RDWR | O_NOFOLLOW);
    struct stat stats;
    assert(fd >= 0 && !fstat(fd, &stats) && S_ISREG(stats.st_mode));
    Media media{fd, uint64_t(stats.st_size)};
    auto scratch = std::make_unique<ext2::MutationWorkspace>();
    ext2::Workspace work;
    ext2::Mutator writer;
    ext4::JournalOptions options;
    const bool full = !strcmp(argv[2], "journal");
    if (full)
        options.data = ext4::DataMode::journal;
    else
        assert(!strcmp(argv[2], "fast"));
    assert(!writer.open(media.writer(), work, *scratch, ext2::Format::ext4, options));
    const auto& fs = writer.volume();
    assert(fs.blocks() > UINT32_MAX && fs.block_bytes() == 4096 && fs.fast_commit());
    ext2::Inode root, file;
    assert(!fs.inode(2, root));
    constexpr auto now = 1797000000;
    assert(!writer.create(root, "upper", TU_S_IFREG | 0600, 0, 0, now, file));
    file.allocation_group = writer.groups() - 1;
    uint8_t data[4096];
    for (unsigned i = 0; i < 12; ++i) {
        memset(data, 0x30 + i, sizeof(data));
        assert(writer.write(file, i * 8192, data, sizeof(data), now) == 4096);
    }
    assert(!writer.truncate(file, 8 * 8192, now, 2));
    assert(!writer.sync());
    if (!full) {
        // Exercise 48-bit ranges wholly replayable inside the inode.
        // The fragmented external tree above needs a physical log.
        assert(!writer.create(root, "fast", TU_S_IFREG | 0600, 0, 0, now, file));
        file.allocation_group = writer.groups() - 1;
        assert(!writer.checkpoint());
    }
    const auto offset = uint64_t(12) << 40;
    memset(data, 0x75, sizeof(data));
    assert(writer.write(file, offset, data, sizeof(data), now) == 4096);
    file_pages::Range run;
    assert(!fs.range(file, offset, sizeof(data), run));
    assert(!run.hole && run.disk / 4096 > UINT32_MAX);
    media.cut = full;
    if (full) {
        assert(writer.sync() == -TU_EIO && media.committed && media.failed);
        assert(writer.sync() == -TU_EIO && writer.close() == -TU_EIO);
    } else {
        assert(!writer.sync() && writer.journal_stats().fast == 1);
    }
    assert(!close(fd));
    printf("PASS: ext4 %s interruption at physical block %llu\n", argv[2],
           static_cast<unsigned long long>(run.disk / 4096));
}
