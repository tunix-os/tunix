// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ext2_mutation.hpp>
#include <kernel/block_device.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>

// Regular-file backing for host fixtures. Trace the controller-visible
// writes and barriers, including requests with an ambiguous completion.
struct Disk {
    uint8_t* data;
    size_t size;
    FILE* trace = nullptr;
    kernel::ext2::Mutator* periodic = nullptr;
    unsigned attempts = 0, interrupt = 0;
    bool lost_completion = false, failed = false, poisoned = false;
    uint64_t watch_first = 0, watch_end = 0, watch_reads = 0;
    unsigned seals = 0;
    bool decline_fua = false, unfenced = false;

    long submit(uint64_t off, const void* bytes, size_t n) {
        assert(!failed && !poisoned && off <= size && n <= size - off);
        failed = ++attempts == interrupt;
        if (!failed || lost_completion) {
            record(off, bytes, n);
            if (n)
                memcpy(data + off, bytes, n);
        }
        return failed ? -TU_EIO : 0;
    }

    // Exercise the same gather path as an aligned 4-KiB partition. Failures
    // can occur partway through a descriptor, its payload, or home checkpoint.
    static void batched(kernel::ext4::JournalOptions& options) {
        options.aligned_log = true;
        options.seal = [](void* p, uint64_t at, const uint8_t* bytes, unsigned n) -> long {
            auto& disk = *static_cast<Disk*>(p);
            assert(n == 4096 && !(at % n));
            if (disk.decline_fua)
                return -TU_ENOTSUP;
            assert(!disk.unfenced);
            ++disk.seals;
            // Only this command becomes durable. It must begin a new
            // trace batch after the fence covering its dependencies.
            const auto rc = disk.submit(at, bytes, n);
            disk.record(0, nullptr, 0);
            return rc;
        };
        options.write_ranges = [](void* p, kernel::block::WriteSpan* spans,
                                  unsigned count) -> long {
            auto& disk = *static_cast<Disk*>(p);
            for (unsigned i = 0; i < count; ++i)
                if (auto e = disk.submit(spans[i].offset, spans[i].data, spans[i].bytes))
                    return e;
            return 0;
        };
    }

    void record(uint64_t at, const void* bytes, uint64_t n) {
        if (n || !at)
            unfenced = n != 0;
        if (!trace)
            return;
        uint64_t header[]{at, n};
        assert(fwrite(header, sizeof(header), 1, trace) == 1);
        if (n)
            assert(fwrite(bytes, n, 1, trace) == 1);
    }

    kernel::ext2::Writer writer() {
        return {reader(),
                this,
                [](void* p, uint64_t off, const void* data, size_t n) -> long {
                    return static_cast<Disk*>(p)->submit(off, data, n);
                },
                [](void* p) { return static_cast<Disk*>(p)->submit(0, nullptr, 0); },
                [](void* p, long error) {
                    auto& disk = *static_cast<Disk*>(p);
                    assert(error == -TU_EIO && disk.failed && !disk.poisoned);
                    disk.poisoned = true;
                },
                nullptr,
                nullptr,
                true,
                nullptr,
                true};
    }

    kernel::partition::Reader reader() {
        return {this, size / 512, 512, [](void* p, uint64_t offset, void* out, size_t bytes) {
                    auto& d = *static_cast<Disk*>(p);
                    assert(offset <= d.size && bytes <= d.size - offset);
                    if (offset < d.watch_end && d.watch_first < offset + bytes)
                        ++d.watch_reads;
                    memcpy(out, d.data + offset, bytes);
                    return true;
                }};
    }
};
