// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Force fragmentation without exhausting the free-page pool. Use public VM
 * operations only. A retained page in every huge span also catches lost data
 * after either synchronous migration or a deferred scan. */
#include "measure.h"

enum { probes = 48, trials = 3, modes = 5, combinations = modes * 2 + 1 };

static void* reserve(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    return p;
}

static volatile unsigned char* align_span(void* p) {
    return (volatile unsigned char*)(((uintptr_t)p + span - 1) & ~(uintptr_t)(span - 1));
}

static unsigned char marker(size_t n) {
    return 1 + n % 251;
}

static size_t fragment(volatile unsigned char* p, size_t limit) {
    size_t filled = 0;
    setting("vm.thp.defrag", 1, 0);
    while (setting("vm.free_2m_spans", 0, 0)) {
        CHECK(filled < limit);
        volatile unsigned char* at = p + filled * span;
        at[0] = marker(filled);
        CHECK(!madvise((void*)(at + page), span - page, MADV_DONTNEED));
        ++filled;
    }
    return filled;
}

// Automatic faults require a local sequential access pattern. Prefault the
// previous two base pages in the preceding span, outside the timed region.
// Hold all trial allocations until validation to avoid recycling a free PMD.
static U sample(unsigned trial, unsigned mode, int advised, volatile unsigned char* targets) {
    U elapsed[probes];
    U order = setting("vm.thp.small_order", 0, 0);
    U base = setting("vm.thp.faults", 0, 0);
    U small = setting("vm.thp.small_faults", 0, 0);
    U attempts = setting("vm.thp.compactions", 0, 0);
    U compacted = setting("vm.thp.compacted", 0, 0);
    U moved = setting("vm.thp.migrated", 0, 0);
    U missed = setting("vm.thp.fallbacks", 0, 0);
    setting("vm.thp.defrag", 1, mode);
    for (size_t i = 0; i < probes; ++i) {
        volatile unsigned char* at = targets + (2 * i + 1) * span;
        U begin = now();
        at[0] = marker(i);
        elapsed[i] = now() - begin;
        // Eight-fault bursts followed by at least one page-daemon turn.
        if (i % 8 == 7)
            CHECK(!usleep(20000));
    }
    setting("vm.thp.defrag", 1, 0);
    base = setting("vm.thp.faults", 0, 0) - base;
    small = setting("vm.thp.small_faults", 0, 0) - small;
    attempts = setting("vm.thp.compactions", 0, 0) - attempts;
    compacted = setting("vm.thp.compacted", 0, 0) - compacted;
    moved = setting("vm.thp.migrated", 0, 0) - moved;
    missed = setting("vm.thp.fallbacks", 0, 0) - missed;
    // Finish touching every page to distinguish cheap base-page faults
    // from fast population of the whole working set. Exclude burst pacing.
    U finish = now();
    for (size_t i = 0; i < probes; ++i) {
        volatile unsigned char* at = targets + (2 * i + 1) * span;
        for (size_t n = page; n < span; n += page)
            at[n] = marker(i + n / page);
    }
    finish = now() - finish;
    for (size_t i = 0; i < probes; ++i)
        finish += elapsed[i];
    qsort(elapsed, probes, sizeof(*elapsed), compare);
    printf(
        "vm-fragment timing trial=%u mode=%u advised=%d order=%llu probes=%u p50_ns=%llu p95_ns=%llu "
        "max_ns=%llu pmd=%llu small=%llu attempts=%llu compacted=%llu moved=%llu missed=%llu fill_us=%llu\n",
        trial, mode, advised, order, probes, elapsed[probes / 2], elapsed[probes * 95 / 100],
        elapsed[probes - 1], base, small, attempts, compacted, moved, missed, finish / 1000);
    CHECK(missed + base >= probes);
    if (!mode && missed)
        CHECK(order ? small : !small);
    if (!mode || (!advised && mode == 2))
        CHECK(!attempts);
    return moved;
}

int main(void) {
    U original = setting("vm.thp.defrag", 0, 0);
    U order = setting("vm.thp.small_order", 0, 0);
    CHECK(order);
    unsigned background = setting("vm.thp.background", 0, 0);
    setting("vm.thp.background", 1, 0);
    CHECK(setting("vm.thp.enabled", 0, 0) == 2);
    const size_t free_pages = setting("vm.free_pages", 0, 0);
    const size_t limit = free_pages / (span / page);
    CHECK(limit && limit < SIZE_MAX / span - 1);
    const size_t length = (limit + 1) * span;
    void* mapping = reserve(length);
    volatile unsigned char* p = align_span(mapping);
    CHECK(!madvise((void*)p, limit * span, MADV_HUGEPAGE));
    size_t marked = 0;
    U moved = 0;
    for (unsigned trial = 0; trial < trials; ++trial) {
        for (unsigned j = 0; j < combinations; ++j) {
            unsigned combination = (j + 3 * trial) % combinations;
            // Add a 4 KiB fallback control with defragmentation disabled.
            int control = combination == 2 * modes;
            unsigned mode = control ? 0 : combination / 2;
            int advised = combination % 2;
            setting("vm.thp.small_order", 1, control ? 0 : order);
            size_t bytes = (2 * probes + 1) * span;
            void* region = reserve(bytes);
            volatile unsigned char* targets = align_span(region);
            for (size_t i = 0; i < probes; ++i) {
                volatile unsigned char* at = targets + (2 * i + 1) * span;
                at[-2 * page] = 1;
                at[-page] = 2;
            }
            if (advised)
                CHECK(!madvise(region, bytes, MADV_HUGEPAGE));
            const size_t used = fragment(p, limit);
            CHECK(used);
            marked += used;
            CHECK(setting("vm.free_pages", 0, 0) > free_pages / 2);
            moved += sample(trial, mode, advised, targets);
            for (size_t i = 0; i < probes; ++i) {
                volatile unsigned char* at = targets + (2 * i + 1) * span;
                CHECK(at[-2 * page] == 1 && at[-page] == 2);
                for (size_t k = 0; k < span; k += page)
                    CHECK(at[k] == marker(i + k / page));
            }
            for (size_t n = 0; n < used; ++n)
                CHECK(p[n * span] == marker(n));
            CHECK(!munmap(region, bytes));
            // Reset the fragmentation pattern for every mode, including
            // occupancy left by the previous round of successful migration.
            CHECK(!madvise((void*)p, used * span, MADV_DONTNEED));
        }
    }
    CHECK(moved);
    CHECK(!munmap(mapping, length));
    setting("vm.thp.small_order", 1, order);
    setting("vm.thp.defrag", 1, original);
    setting("vm.thp.background", 1, background);
    printf("vm-fragment verified moved=%llu marked=%zu free_spans=%llu\n", moved, marked,
           setting("vm.free_2m_spans", 0, 0));
    puts("VM benchmark passed");
    return 0;
}
