// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/writeback_state.hpp>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
using namespace kernel::cache;

int main() {
    SyncRanges r;
    r.add(10, 2);
    r.add(20, 2);
    r.add(12, 8);
    assert(r.count() == 1 && r.first()->first == 10 && r.first()->count == 12);
    r.add(0, 1);
    r.add(40, 2);
    r.add(0, 42);
    assert(r.count() == 1 && r.first()->count == 42);
    r.clear();
    constexpr size_t sparse = 4096;
    for (size_t i = sparse; i; --i)
        r.add((i - 1) * 2, 1);
    assert(!r.needs_full_sync() && r.count() == sparse);
    auto* range = r.first();
    for (size_t i = 0; i < sparse; ++i) {
        assert(range && range->first == i * 2 && range->count == 1);
        range = r.next(*range);
    }
    assert(!range);
    r.add(0, sparse * 2);
    assert(r.count() == 1 && r.first()->first == 0 && r.first()->count == sparse * 2);
    r.clear();
    r.add(UINT64_MAX, 1);
    assert(r.needs_full_sync());
    // Deterministic randomized union must never omit a published dependency.
    uint32_t random = 1;
    for (unsigned trial = 0; trial < 1000; ++trial) {
        r.clear();
        bool expected[256]{};
        for (unsigned step = 0; step < 128; ++step) {
            random = random * 1664525u + 1013904223u;
            unsigned first = random % 240, count = 1 + (random >> 24) % 16;
            r.add(first, count);
            for (unsigned i = first; i < first + count; ++i)
                expected[i] = true;
        }
        assert(!r.needs_full_sync());
        for (unsigned i = 0; i < 256; ++i) {
            bool found = false;
            for (auto* region = r.first(); region; region = r.next(*region))
                found |= i >= region->first && i - region->first < region->count;
            assert(found == expected[i]);
        }
    }
    WritebackErrors errors;
    uint64_t first = errors.sample(), independent = first;
    errors.record(-5);
    assert(errors.observe(first) == -5 && !errors.observe(first));
    assert(errors.observe(independent) == -5);
    auto newly_opened = errors.sample();
    assert(!errors.observe(newly_opened));
    errors.record(-28);
    assert(errors.observe(first) == -28 && errors.observe(newly_opened) == -28);
    uint64_t shared = errors.sample();
    std::thread writer([&] {
        for (unsigned i = 0; i < 10000; ++i)
            errors.record(-5);
    });
    std::vector<std::thread> readers;
    for (unsigned i = 0; i < 4; ++i)
        readers.emplace_back([&] {
            uint64_t previous = 0;
            for (unsigned n = 0; n < 10000; ++n) {
                const auto error = errors.observe(shared);
                assert(!error || error == -5);
                const auto current = __atomic_load_n(&shared, __ATOMIC_ACQUIRE) >> 32;
                assert(current >= previous);
                previous = current;
            }
        });
    writer.join();
    for (auto& thread : readers)
        thread.join();
    (void)errors.observe(shared);
    assert(shared == errors.sample());
    puts("PASS: dependency union/overflow and independent/shared monotonic error cursors");
}
