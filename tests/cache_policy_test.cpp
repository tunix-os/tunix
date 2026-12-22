// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cache_policy.hpp>
#include <cassert>
#include <initializer_list>
#include <cstdio>
using kernel::cache::pressure_budget;

int main() {
    assert(pressure_budget(65536, 0, 128, 8192, 4096) == 128);
    assert(pressure_budget(1024, 8192, 8192, 8192, 4096) == 8192);
    assert(pressure_budget(0, 128, 128, 8192, 4096) == 128);
    assert(pressure_budget(1000000, 32768, 32768, 8192, 4096) == 8192);
    assert(pressure_budget(1u << 20, 65536, 65536, UINT32_MAX, 4096) == 81920);
    assert(pressure_budget(4100, 65536, 65536, UINT32_MAX, 4096) == 65540);
    // At the 75% growth threshold, empty slots need backing first.
    assert(pressure_budget(4096 + 16384, 49152, 65536, UINT32_MAX, 4096) == 65536);
    assert(pressure_budget(4096 + 16391, 49152, 65536, UINT32_MAX, 4096) == 65543);
    assert(pressure_budget(4096 + 32768, 49152, 65536, UINT32_MAX, 4096) == 81920);
    assert(pressure_budget(4096 + 13, 49152, 65536, 1024, 4096) == 1024);
    using kernel::cache::dirtyable_pages;
    assert(dirtyable_pages(8192, 128, 1024, 128, 65536) == 7296);
    assert(dirtyable_pages(256, 512, 1024, 128, 65536) == 512);
    assert(dirtyable_pages(0, 3, 1024, 128, 65536) == 128);
    assert(dirtyable_pages(UINT64_MAX, UINT32_MAX, 1024, 128, UINT32_MAX) == UINT32_MAX);
    assert(kernel::cache::dirty_limits(1u << 24, 50, 25, 0).hard == (1u << 23));
    assert(kernel::cache::dirty_limits(1u << 24, 75, 25, 32768).hard == 32768);
    for (unsigned free = 0; free < 100000; free += 113)
        for (unsigned current = 128; current <= 32768; current *= 2) {
            auto value = pressure_budget(free, current, current, 32768, 4096);
            assert(value >= 128 && value <= 32768);
            if (free < 4096)
                assert(value <= current);
        }
    for (unsigned pages : {128u, 8192u, 32768u})
        for (unsigned percent = 25; percent <= 75; ++percent)
            for (unsigned background = 1; background < 75; ++background) {
                const auto limits = kernel::cache::dirty_limits(pages, percent, background, 1024);
                assert(limits.background < limits.hard && limits.hard <= 1024);
                uint64_t previous = 0;
                for (unsigned dirty = 0; dirty <= limits.hard + 1; ++dirty) {
                    const auto pause = kernel::cache::dirty_pause(dirty, limits, 100000);
                    assert(pause >= previous && pause <= 100000);
                    assert(dirty > limits.background || !pause);
                    previous = pause;
                }
            }
    puts("PASS: cache pressure reserve, growth ceiling, hysteresis and bounded shrink");
}
