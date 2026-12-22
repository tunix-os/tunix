// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/interval_timer_model.hpp>
#include <cassert>

int main() {
    using namespace kernel::interval_timer;
    uint64_t value = 71;
    assert(!duration({-1, 0}, value) && value == 71);
    assert(!duration({0, -1}, value) && !duration({0, 1000000}, value));
    assert(!duration({INT64_MAX, 0}, value));
    assert(duration({2, 999999}, value) && value == 2999999000ull);
    assert(duration({0, 0}, value) && !value);
    assert(deadline(UINT64_MAX, 0, value) && !value);
    assert(!deadline(UINT64_MAX, 1, value));
    assert(!deadline(UINT64_MAX - 2, 2, value));
    assert(deadline(UINT64_MAX - 2, 1, value) && value == UINT64_MAX - 1);
    assert(deadline(100, 200, value) && value == 300);
    assert(public_time(0).tv_usec == 0 && public_time(1).tv_usec == 1);
    assert(public_time(999999999).tv_sec == 1 && public_time(999999999).tv_usec == 0);
    assert(public_time(UINT64_MAX).tv_sec == 18446744073ll);
    assert(!next(100, 0, 100));
    assert(next(100, 7, 99) == 100 && next(100, 7, 100) == 107);
    assert(next(100, 7, 120) == 121 && next(100, 7, 121) == 128);
    assert(!next(0, 1, UINT64_MAX) && !next(UINT64_MAX, 1, UINT64_MAX));
    assert(!next(UINT64_MAX - 2, 2, UINT64_MAX - 2));
    assert(next(UINT64_MAX - 2, 1, UINT64_MAX - 2) == UINT64_MAX - 1);
    assert(alarm_seconds(0) == 0 && alarm_seconds(1) == 1);
    assert(alarm_seconds(second) == 1 && alarm_seconds(second + 1) == 2);
    assert(alarm_seconds(UINT64_MAX) == UINT32_MAX);
    // Every skipped-period result stays strictly future and on the original phase.
    for (uint64_t period = 1; period < 1000; period += 7)
        for (uint64_t now = 10; now < 100000; now += 113) {
            const auto future = next(10, period, now);
            assert(future > now && future - now <= period && (future - 10) % period == 0);
        }
}
