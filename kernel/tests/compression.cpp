// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compression.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/ram_copy.hpp>
#include <new>

namespace kernel::vm::compressed {
bool self_test() {
#if TUNIX_SELF_TESTS
    struct Storage {
        Scratch scratch;
        uint8_t page[page_bytes], restored[page_bytes];
        Handle* handles[96]{};
    };

    auto* allocation = memory::allocate(sizeof(Storage));
    if (!allocation)
        return false;
    auto& storage = *new (allocation) Storage;
    const auto previous = limit();
    configure(16u << 20);
    unsigned phase = 0;
    auto run = [&] {
        phase = 1;
        for (unsigned i = 0; i < page_bytes; ++i)
            storage.page[i] = uint8_t(i * 31 + (i >> 6));
        for (size_t budget = 0; budget < 3; ++budget) {
            test_allocations(budget);
            auto* handle = compress(storage.scratch, storage.page);
            test_allocations(SIZE_MAX);
            const bool okay = budget < 2 ? !handle : handle != nullptr;
            release(handle);
            if (!okay || stats().charged_bytes || stats().entries)
                return false;
        }
        phase = 2;
        for (unsigned i = 0; i < 96; ++i) {
            uint32_t random = i + 1;
            for (unsigned byte = 0; byte < page_bytes; ++byte) {
                random ^= random << 13;
                random ^= random >> 17;
                random ^= random << 5;
                storage.page[byte] = byte < 1100 ? uint8_t(random) : uint8_t(byte % 13);
            }
            auto* handle = compress(storage.scratch, storage.page);
            storage.handles[i] = handle;
            if (!handle || !restore(*handle, storage.scratch, storage.restored))
                return false;
            for (unsigned byte = 0; byte < page_bytes; ++byte)
                if (storage.page[byte] != storage.restored[byte])
                    return false;
        }
        phase = 3;
        for (unsigned i = 0; i < 96; i += 2) {
            release(storage.handles[i]);
            storage.handles[i] = nullptr;
        }
        (void)compact(96);
        configure(0);
        for (unsigned i = 1; i < 96; i += 2)
            if (!restore(*storage.handles[i], storage.scratch, storage.restored))
                return false;
        for (auto*& handle : storage.handles) {
            release(handle);
            handle = nullptr;
        }
        if (stats().charged_bytes || stats().metadata_bytes || stats().entries)
            return false;
        phase = 4;
        configure(16u << 20);
        for (auto& byte : storage.page)
            byte = 0;
        auto* zero = compress(storage.scratch, storage.page);
        const bool same = zero && stats().repeated_entries == 1 &&
                          restore(*zero, storage.scratch, storage.restored);
        release(zero);
        return same && !stats().charged_bytes && !stats().metadata_bytes && !stats().entries;
    };
    const bool okay = run();
    test_allocations(SIZE_MAX);
    for (auto* handle : storage.handles)
        release(handle);
    configure(previous);
    storage.~Storage();
    memory::deallocate(allocation);
    if (okay)
        console::printf("vm-compression: codec, packed store, OOM and handle compaction passed\n");
    else
        console::printf("vm-compression: store test phase=%u failed\n", phase);
    return okay;
#else
    return true;
#endif
}
}
