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
    assert(r.used == 1 && r.ranges[0].first == 10 && r.ranges[0].count == 12);
    r.add(0, 1);
    r.add(40, 2);
    r.add(0, 42);
    assert(r.used == 1 && r.ranges[0].count == 42);
    r.clear();
    for (unsigned i = 0; i < SyncRanges::capacity; ++i)
        r.add(i * 2, 1);
    assert(!r.overflow && r.used == SyncRanges::capacity);
    r.add(10000, 1);
    assert(r.overflow);
    r.clear();
    r.add(UINT64_MAX, 1);
    assert(r.overflow);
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
        assert(!r.overflow);
        for (unsigned i = 0; i < 256; ++i) {
            bool found = false;
            for (unsigned n = 0; n < r.used; ++n)
                found |= i >= r.ranges[n].first && i - r.ranges[n].first < r.ranges[n].count;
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
