// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/mman.h>
#include <cassert>
#include <cstdio>
#include <vector>
#include <tunix/loader_object.hpp>

namespace {
struct Change {
    void* address;
    size_t bytes;
    int permissions;
};

std::vector<Change> changes;
int fail_at = -1;
}

extern "C" int mprotect(void* address, size_t bytes, int permissions) noexcept {
    assert((permissions & (PROT_WRITE | PROT_EXEC)) != (PROT_WRITE | PROT_EXEC));
    changes.push_back({address, bytes, permissions});
    return int(changes.size()) == fail_at ? -1 : 0;
}

#include "../userspace/ldso/protection.hpp"

static void dynamic_extent() {
    using namespace tunix::loader;

    struct Fixture {
        Dynamic entries[5000];
        uint32_t hash[3];
        Symbol symbols[1];
        char strings[1];
    } image{};

    Phdr headers[]{
        {1, 4, 0, 0, 0, sizeof(image), sizeof(image), 4096},
        {2, 4, 0, 0, 0, sizeof(image.entries), sizeof(image.entries), alignof(Dynamic)},
    };
    for (auto& entry : image.entries)
        entry.tag = 0x70000001;
    image.hash[1] = 1;
    image.entries[4995] = {4, offsetof(Fixture, hash)};
    image.entries[4996] = {5, offsetof(Fixture, strings)};
    image.entries[4997] = {6, offsetof(Fixture, symbols)};
    image.entries[4998] = {10, sizeof(image.strings)};
    image.entries[4999] = {};
    const Object source{.base = uintptr_t(&image), .phdr = headers, .count = 2};
    auto object = source;
    size_t tls = 0;
    const char* error = nullptr;
    assert(inspect(object, tls, error) && object.dynamic_count == 5000);
    --headers[1].file_bytes;
    object = source;
    assert(!inspect(object, tls, error));
    headers[1].file_bytes = sizeof(image.entries) - sizeof(Dynamic);
    assert(!inspect(object, tls, error)); // The terminator lies beyond the declared file extent.
    headers[1].file_bytes = sizeof(image.entries);
    headers[1].offset = sizeof(Dynamic);
    assert(!inspect(object, tls, error)); // The load segment describes different file bytes.
}

int main() {
    using namespace tunix::loader;
    dynamic_extent();
    Phdr headers[]{{1, 5, 0, 0, 0, 4096, 4096, 4096},
                   {1, 6, 0, 8192, 0, 8192, 8192, 4096},
                   {0x6474e552, 4, 0, 8192, 0, 4096, 4096, 1}};
    Object object{};
    object.base = 0x100000;
    object.mapped_bytes = 16384;
    object.phdr = headers;
    object.count = 3;
    const char* error = nullptr;
    assert(protect_segments(object, error));
    assert(changes.size() == 3);
    assert(changes[0].permissions == PROT_NONE);
    assert(changes[1].permissions == (PROT_READ | PROT_EXEC));
    assert(changes[2].permissions == (PROT_READ | PROT_WRITE));
    assert(seal_relro(object, error));
    assert(changes.size() == 4 && changes[3].permissions == PROT_READ);
    assert(changes[3].address == reinterpret_cast<void*>(0x102000));
    changes.clear();
    assert(protect(object, error) && changes.size() == 4);
    changes.clear();
    fail_at = 2;
    assert(!protect(object, error) && error && changes.size() == 2);
    fail_at = -1;
    changes.clear();
    headers[2].address = 4096; // A hole is not backing for RELRO.
    assert(!seal_relro(object, error) && error && changes.empty());

    Phdr split[]{
        {1, 6, 0, 0, 0, 256, 256, 4096},
        {1, 6, 8192, 8192, 0, 4096, 4096, 4096},
        {0x6474e552, 4, 0, 0, 0, 256, 12288, 1},
    };
    object.phdr = split;
    assert(seal_relro(object, error) && changes.size() == 2);
    assert(changes[0].address == reinterpret_cast<void*>(object.base) && changes[0].bytes == 4096);
    assert(changes[1].address == reinterpret_cast<void*>(object.base + 8192) &&
           changes[1].bytes == 4096);
    changes.clear();
    split[1].flags = 5;
    assert(!seal_relro(object, error) && changes.empty());
    puts("PASS: loader RX staging, deferred RELRO, W^X and protection failures");
}
