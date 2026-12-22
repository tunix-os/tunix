// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
using namespace kernel;

// Disposable file-backed host fixture. Fences are counted, not timed as hardware
// durability: only final msync persists the fixture for independent e2fsck.
struct Image {
    unsigned char* data;
    size_t bytes;
    uint64_t fences = 0;

    ext2::Writer writer() {
        return {{this, bytes / 512, 512,
                 [](void* p, uint64_t o, void* b, size_t n) {
                     auto& i = *static_cast<Image*>(p);
                     if (o > i.bytes || n > i.bytes - o)
                         return false;
                     memcpy(b, i.data + o, n);
                     return true;
                 }},
                this,
                [](void* p, uint64_t o, const void* b, size_t n) -> long {
                    auto& i = *static_cast<Image*>(p);
                    if (o > i.bytes || n > i.bytes - o)
                        return -TU_EIO;
                    memcpy(i.data + o, b, n);
                    return 0;
                },
                [](void* p) -> long {
                    ++static_cast<Image*>(p)->fences;
                    return 0;
                },
                [](void*, long) { assert(false); }};
    }
};

int main(int argc, char** argv) {
    assert(argc == 2 || argc == 3);
    const bool geometry_test = argc == 3 && !strcmp(argv[2], "geometry");
    const bool htree_test = argc == 3 && !strcmp(argv[2], "large-htree");
    const bool fragmented = argc == 3 && !geometry_test && !htree_test;
    int fd = open(argv[1], O_RDWR);
    assert(fd >= 0);
    struct stat st{};
    assert(!fstat(fd, &st));
    auto* data = static_cast<unsigned char*>(
        mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    assert(data != MAP_FAILED);
    Image image{data, size_t(st.st_size)};
    auto geometry = std::make_unique<ext2::Workspace>();
    auto scratch = std::make_unique<ext2::MutationWorkspace>();
    ext2::Mutator mutator;
    assert(!mutator.open(image.writer(), *geometry, *scratch));
    ext2::Inode root, file, neighbor;
    assert(!mutator.volume().inode(2, root));
    if (geometry_test) {
        const auto group = mutator.groups() - 1;
        assert(group >= 1024);
        assert(!mutator.create(root, "high-group", TU_S_IFREG | 0600, 0, 0, 0, file));
        file.allocation_group = group;
        const char content[] = "high block group";
        assert(mutator.write(file, 0, content, sizeof(content), 0) == sizeof(content));
        assert(file.allocation_group == group);
        assert(!mutator.close());
        {
            ext2::Workspace fresh;
            ext2::Volume volume;
            assert(!volume.open(image.writer().reader, fresh));
            assert(!volume.inode(2, root) && !volume.lookup(root, "high-group", file));
            char observed[sizeof(content)];
            assert(!volume.read(file, 0, observed, sizeof(observed)) &&
                   !memcmp(observed, content, sizeof(content)));
        }
        assert(!msync(data, st.st_size, MS_SYNC) && !munmap(data, st.st_size));
        close(fd);
        printf("PASS: %u ext2 groups, allocation and reopen in group %u\n", group + 1, group);
        return 0;
    }
    if (htree_test) {
        ext2::Inode directory;
        assert(!mutator.volume().lookup(root, "large", directory));
        assert((directory.flags & ext2::htree::indexed) && directory.size > 16 * 1024 * 1024);
        for (unsigned n : {0u, 67999u}) {
            char name[247];
            assert(snprintf(name, sizeof(name), "%05u-", n) == 6);
            memset(name + 6, 'x', 240);
            name[246] = 0;
            assert(!mutator.volume().lookup(directory, name, file));
        }
        assert(!mutator.create(directory, "tunix-insert", TU_S_IFREG | 0600, 0, 0, 0, file));
        assert(!mutator.volume().lookup(directory, "tunix-insert", file));
        assert(!mutator.close());
        assert(!msync(data, st.st_size, MS_SYNC) && !munmap(data, st.st_size));
        close(fd);
        printf("PASS: lookup and insertion in a %llu-byte ext2 HTree\n",
               (unsigned long long)directory.size);
        return 0;
    }
    assert(!mutator.create(root, "dvd-size", TU_S_IFREG | 0600, 0, 0, 1700000000, file));
    if (fragmented)
        assert(!mutator.create(root, "neighbor", TU_S_IFREG | 0600, 0, 0, 1700000000, neighbor));
    unsigned char payload[65536];
    memset(payload, 0xa5, sizeof(payload));
    constexpr uint64_t size = 4ull * 1024 * 1024 * 1024;
    while (file.size < size) {
        assert(mutator.write(file, file.size, payload, sizeof(payload), 1700000001) ==
               sizeof(payload));
        if (fragmented)
            assert(mutator.write(neighbor, neighbor.size, payload, 4096, 1700000001) == 4096);
    }
    assert(!mutator.unlink(root, "dvd-size", file, false, 1700000002));
    const auto fences = image.fences;
    const auto start = std::chrono::steady_clock::now();
    assert(!mutator.drop(file, 1700000002, 4096));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    printf("4-GiB orphan reclamation: fences=%llu host_elapsed_ms=%lld\n",
           (unsigned long long)(image.fences - fences),
           (long long)std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    assert(image.fences - fences < 4096);
    if (fragmented) {
        unsigned char observed[4096];
        for (uint64_t offset = 0; offset < neighbor.size; offset += sizeof(observed)) {
            assert(!mutator.volume().read(neighbor, offset, observed, sizeof(observed)));
            assert(!memcmp(observed, payload, sizeof(observed)));
        }
    }
    assert(!mutator.close());
    assert(!msync(data, st.st_size, MS_SYNC));
    assert(!munmap(data, st.st_size));
    close(fd);
}
