// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cache_readahead.hpp>
#include <assert.h>
#include <stdio.h>
using kernel::cache::Readahead;

int main() {
    constexpr uint64_t page = Readahead::page_bytes;
    Readahead stream;
    assert(!stream.observe(0, page, 100 * page, 16).pages);
    auto next = stream.observe(page, 2 * page, 100 * page, 16);
    assert(next.first == 2 && next.pages == 2);
    stream.issued(next);
    // Metadata probes neither issue work nor reset the active sequential stream.
    assert(!stream.observe(17, 31, 100 * page, 16).pages);
    next = stream.observe(2 * page, 3 * page, 100 * page, 16);
    assert(next.first == 4 && next.pages == 4);
    stream.issued(next);
    uint64_t horizon = 8;
    unsigned jobs = 2;
    for (uint64_t i = 3; i < 80; ++i) {
        next = stream.observe(i * page, (i + 1) * page, 100 * page, 16);
        if (!next.pages)
            continue;
        assert(next.first >= horizon && next.pages <= 16 && next.first + next.pages <= 100);
        horizon = next.first + next.pages;
        stream.issued(next);
        ++jobs;
    }
    assert(jobs < 12); // Extend bounded windows, not one overlapping job per read.
    assert(!stream.observe(90 * page, 91 * page, 94 * page + 17, 4).pages);
    next = stream.observe(91 * page, 92 * page, 94 * page + 17, 4);
    assert(next.first == 92 && next.pages == 2);
    stream.issued(next);
    assert(!stream.observe(92 * page, 93 * page, 94 * page + 17, 4).pages);
    assert(!stream.observe(UINT64_MAX - 4095, UINT64_MAX, UINT64_MAX, 16).pages);
    assert(!stream.observe(0, page, page - 1, 16).pages);
    assert(!stream.observe(0, page, 16 * page, 0).pages);
    Readahead advised;
    next = advised.observe(6 * page, 7 * page, 20 * page, 8, true);
    assert(next.first == 7 && next.pages == 8);
    advised.issued(next);
    assert(!advised.observe(7 * page, 8 * page, 20 * page, 8, true).pages);
    next = advised.observe(17 * page, 18 * page, 20 * page, 8, true);
    assert(next.first == 18 && next.pages == 2);
    Readahead large;
    bool full_window = false;
    for (unsigned i = 0; i < 400; ++i) {
        const auto plan = large.observe(i * page, (i + 1) * page, 512 * page, 64);
        assert(plan.pages <= 64 && plan.first + plan.pages <= 512);
        if (plan.pages) {
            full_window |= plan.pages == 64;
            large.issued(plan);
        }
    }
    assert(full_window);
    Readahead merged;
    auto miss = [&](unsigned index, unsigned cap = 16) {
        return merged.merge_miss(index * page, (index + 1) * page, 24 * page + 17, cap);
    };
    assert(!miss(0));
    assert(miss(1) == 2);
    assert(miss(4) == 4);
    assert(miss(9, 3) == 3);
    assert(!miss(15));
    assert(miss(16) == 2);
    assert(miss(19) == 4);
    assert(!miss(23));
    assert(!miss(1) && !miss(2, 0));
    Readahead left, right;
    for (unsigned i = 0; i < 8; ++i) {
        const auto a = left.observe(i * page, (i + 1) * page, 20 * page, 4);
        const auto b = right.observe(i * page, (i + 1) * page, 20 * page, 4);
        assert(a.first == b.first && a.pages == b.pages);
        if (a.pages) {
            left.issued(a);
            right.issued(b);
        }
    }
    puts(
        "PASS: readahead growth, nonoverlapping horizon, metadata probes, reset and extent bounds");
}
