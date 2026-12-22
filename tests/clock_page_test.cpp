// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "include/tunix/clock_page.hpp"
#include <cassert>
#include <cstdio>

int main() {
    using tunix::clock::convert;
    uint64_t ns = 77;
    assert(convert(100, 10, 5, 1ull << 24, 24, 0, ns) && ns == 95);
    assert(convert(100, 10, 5, 1ull << 24, 24, 100, ns) && ns == 100);
    assert(convert(10, 10, 5, 1ull << 24, 24, 0, ns) && ns == 5);
    assert(!convert(9, 10, 5, 1ull << 24, 24, 0, ns));
    assert(!convert(10, 10, 5, 0, 24, 0, ns));
    assert(!convert(10, 10, 5, 1, 64, 0, ns));
    assert(!convert(UINT64_MAX, 0, 0, UINT64_MAX, 24, 0, ns));
    assert(!convert(1, 0, UINT64_MAX, 1ull << 24, 24, 0, ns));
    assert(convert(UINT64_MAX, 0, 0, 1ull << 24, 24, 0, ns) && ns == UINT64_MAX);
    puts("clock page: epochs, floor, fixed-point and overflow boundaries passed");
}
