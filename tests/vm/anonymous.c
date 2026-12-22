// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Anonymous VM qualification. Counters include the entire guest, including
 * fork and teardown. Measure the data loop separately from serial output. */
#include "measure.h"
#include <sys/wait.h>
#include <fcntl.h>

enum { bytes = 128 * 1024 * 1024, pages = bytes / page };

struct policy {
    const char* name;
    unsigned enabled, large, order, background, advised;
};

static const struct policy modes[] = {
    {"off", 0, 0, 0, 0, 0},  {"advice", 1, 1, 4, 1, 1},   {"small", 2, 0, 4, 0, 0},
    {"auto", 2, 1, 4, 1, 0}, {"deferred", 2, 0, 4, 1, 0}, {"pmd", 2, 1, 0, 0, 0},
};

static void configure(struct policy p) {
    setting("vm.thp.enabled", 1, p.enabled);
    setting("vm.thp.pmd_fault", 1, p.large);
    setting("vm.thp.small_order", 1, p.order);
    setting("vm.thp.background", 1, p.background);
}

static void sample(unsigned trial, int sparse, struct policy mode) {
    static U latency[pages];
    const size_t stride = sparse ? span : page;
    const size_t samples = bytes / stride;
    U faults = setting("vm.user_faults", 0, 0), zero = setting("vm.zero_pages", 0, 0);
    U tlbs = setting("vm.tlb_shootdowns", 0, 0), remote = setting("vm.tlb_targets", 0, 0);
    U available = setting("vm.free_2m_spans", 0, 0);
    U large = setting("vm.thp.faults", 0, 0);
    U small = setting("vm.thp.small_faults", 0, 0);
    U promoted = setting("vm.thp.promotions", 0, 0);
    U free_pages = setting("vm.free_pages", 0, 0);
    volatile unsigned char* p =
        mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    if (mode.advised)
        CHECK(!madvise((void*)p, bytes, MADV_HUGEPAGE));
    U begin = now();
    for (size_t i = 0; i < samples; ++i) {
        U start = now();
        p[i * stride] = (unsigned char)(i + 1);
        latency[i] = now() - start;
    }
    U touch = now() - begin;
    U used = free_pages - setting("vm.free_pages", 0, 0);
    U spans = available - setting("vm.free_2m_spans", 0, 0);
    large = setting("vm.thp.faults", 0, 0) - large;
    small = setting("vm.thp.small_faults", 0, 0) - small;
    promoted = setting("vm.thp.promotions", 0, 0) - promoted;
    if (sparse && !mode.advised)
        CHECK(!large && !small);
    U sum = 0;
    begin = now();
    // The LCG visits all 2^n indices, in the same order for every variant.
    for (size_t n = 0, index = 0; n < 32 * samples; ++n) {
        index = (index * 1664525u + 1013904223u) & (samples - 1);
        sum += p[index * stride];
    }
    U walk = now() - begin;
    CHECK(sum == 32ull * (sparse ? (samples * (samples + 1) / 2) : (samples / 2 * 255)));
    begin = now();
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (size_t i = 0; i < bytes; i += span)
            p[i] = 0;
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    U cow = now() - begin;
    for (size_t i = 0; i < bytes; i += span)
        CHECK(p[i] == (unsigned char)(i / stride + 1));
    begin = now();
    CHECK(munmap((void*)p, bytes) == 0);
    U retire = now() - begin;
    faults = setting("vm.user_faults", 0, 0) - faults;
    zero = setting("vm.zero_pages", 0, 0) - zero;
    tlbs = setting("vm.tlb_shootdowns", 0, 0) - tlbs;
    remote = setting("vm.tlb_targets", 0, 0) - remote;
    qsort(latency, samples, sizeof(U), compare);
    printf("vm timing trial=%u sparse=%d touch_us=%llu p95_ns=%llu p99_ns=%llu max_ns=%llu "
           "walk_us=%llu fork_us=%llu retire_us=%llu faults=%llu zero=%llu used=%lld "
           "spans=%lld flush=%llu remote=%llu mode=%s large=%llu small=%llu promoted=%llu "
           "p999_ns=%llu\n",
           trial, sparse, touch / 1000, latency[samples * 95 / 100], latency[samples * 99 / 100],
           latency[samples - 1], walk / 1000, cow / 1000, retire / 1000, faults, zero,
           (long long)used, (long long)spans, tlbs, remote, mode.name, large, small, promoted,
           latency[samples * 999 / 1000]);
    fflush(stdout);
}

// Two allocators compete with a 1 kHz periodic foreground thread in the
// two-vCPU guest. Missed ticks are counted, never replayed in a catch-up loop.
static void foreground(struct policy mode, unsigned trial) {
    enum { workers = 2, samples = 750, period = 1000000, chunk = 32 * 1024 * 1024 };

    U delay[samples];
    int results[2];
    pid_t child[workers];
    CHECK(!pipe(results));
    configure(mode);
    U start = now() + 50000000;
    U deadline = start + samples * period;
    for (unsigned i = 0; i < workers; ++i) {
        child[i] = fork();
        CHECK(child[i] >= 0);
        if (!child[i]) {
            close(results[0]);
            U passes = 0;
            while (now() < deadline) {
                volatile char* area =
                    mmap(NULL, chunk, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
                CHECK(area != MAP_FAILED);
                for (unsigned n = 0; n < chunk; n += page)
                    area[n] = 17;
                CHECK(!munmap((void*)area, chunk));
                ++passes;
            }
            CHECK(write(results[1], &passes, sizeof(passes)) == sizeof(passes));
            _exit(0);
        }
    }
    close(results[1]);
    unsigned count = 0;
    for (U due = start; due < deadline;) {
        const struct timespec ts = {due / 1000000000, due % 1000000000};
        int error;
        do {
            error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        } while (error == EINTR);
        CHECK(!error);
        const U elapsed = now();
        CHECK(elapsed >= due);
        delay[count++] = elapsed - due;
        due += (1 + (elapsed - due) / period) * period;
    }
    U total = 0;
    for (unsigned i = 0; i < workers; ++i) {
        U passes;
        int status;
        CHECK(waitpid(child[i], &status, 0) == child[i] && status == 0);
        CHECK(read(results[0], &passes, sizeof(passes)) == sizeof(passes));
        total += passes;
    }
    close(results[0]);
    qsort(delay, count, sizeof(U), compare);
    printf("vm wake mode=%s trial=%u p50_ns=%llu p95_ns=%llu p99_ns=%llu max_ns=%llu "
           "missed=%u completed_mib=%llu\n",
           mode.name, trial, delay[count / 2], delay[count * 95 / 100], delay[count * 99 / 100],
           delay[count - 1], samples - count, total * (chunk >> 20));
}

// Force a real move into a reserved range, even when in-place growth would
// fit. Compare against allocating and copying the same data with libc.
static void relocation(unsigned trial, int copy) {
    const unsigned flags = MAP_ANONYMOUS | MAP_PRIVATE;
    const int rw = PROT_READ | PROT_WRITE;
    unsigned char* from = mmap(NULL, bytes, rw, flags, -1, 0);
    unsigned char* to = mmap(NULL, bytes * 2, PROT_NONE, flags, -1, 0);
    CHECK(from != MAP_FAILED && to != MAP_FAILED);
    for (size_t i = 0; i < pages; ++i)
        from[i * page] = (unsigned char)(i + 1);
    U start = now();
    if (copy) {
        CHECK(mmap(to, bytes * 2, rw, flags | MAP_FIXED, -1, 0) == to);
        memcpy(to, from, bytes);
        CHECK(!munmap(from, bytes));
    } else {
        CHECK(mremap(from, bytes, bytes * 2, MREMAP_FIXED | MREMAP_MAYMOVE, to) == to);
    }
    U moved = now() - start;
    for (size_t i = 0; i < pages; ++i)
        CHECK(to[i * page] == (unsigned char)(i + 1));
    CHECK(!to[bytes]);
    CHECK(!munmap(to, 2 * bytes));
    printf("vm relocation trial=%u copy=%u bytes=%u ns=%llu\n", trial, copy, bytes, moved);
}

static void shared_folios(unsigned trial, int large) {
    const int fd = memfd_create("vm-bench", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, bytes));
    const int rw = PROT_READ | PROT_WRITE;
    volatile unsigned char* a = mmap(NULL, bytes, rw, MAP_SHARED, fd, 0);
    volatile unsigned char* b = mmap(NULL, bytes, rw, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED);
    const int advice = large ? MADV_HUGEPAGE : MADV_NOHUGEPAGE;
    CHECK(!madvise((void*)a, bytes, advice) && !madvise((void*)b, bytes, advice));
    U pmd = setting("vm.thp.shared_pmd", 0, 0);
    U start = now();
    for (size_t i = 0; i < pages; ++i)
        a[i * page] = (unsigned char)(i + 1);
    U filled = now();
    for (size_t i = 0; i < pages; ++i)
        CHECK(b[i * page] == (unsigned char)(i + 1));
    U mapped = now();
    CHECK(!ftruncate(fd, 1));
    U shrunk = now();
    pmd = setting("vm.thp.shared_pmd", 0, 0) - pmd;
    CHECK(a[0] == 1 && !a[1] && !b[1] && (large || !pmd));
    CHECK(!munmap((void*)a, bytes) && !munmap((void*)b, bytes) && !close(fd));
    printf("vm shared trial=%u huge=%u pmd=%llu fill_ns=%llu alias_ns=%llu shrink_ns=%llu\n", trial,
           large, pmd, filled - start, mapped - filled, shrunk - mapped);
}

// Each variant starts with a different, equally sized part of the file.
// Reuse the canonical pages through a private alias, then exercise the
// write fault and truncate paths with a large read translation still live.
static void file_folios(void) {
    enum { length = 4 * span, trials = 4, modes = 3 };

    const int fd = open("/var/folio-probe", O_RDWR);
    CHECK(fd >= 0);
    const U order = setting("vm.cache_folio_order", 0, 0);
    const U file = setting("vm.thp.file", 0, 0);
    U promotions = 0;
    for (unsigned i = 0; i < trials * modes; ++i) {
        const unsigned mode = (i + i / modes) % modes;
        const off_t offset = i * length;
        setting("vm.cache_folio_order", 1, mode ? order : 0);
        setting("vm.thp.file", 1, mode == 2 ? 1 : 0);
        const int rw = PROT_READ | PROT_WRITE;
        volatile uint64_t* a = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, offset);
        volatile uint64_t* b = mmap(NULL, length, rw, MAP_PRIVATE, fd, offset);
        CHECK(a != MAP_FAILED && b != MAP_FAILED);
        const int advice = mode == 2 ? MADV_HUGEPAGE : MADV_SEQUENTIAL;
        CHECK(!madvise((void*)a, length, advice) && !madvise((void*)b, length, advice));
        U pmd = setting("vm.thp.file_pmd", 0, 0);
        U runs = setting("vm.cache_folio_pages", 0, 0);
        U faults = setting("vm.user_faults", 0, 0);
        const U start = now();
        for (unsigned j = 0; j < length / page; ++j)
            CHECK(a[j * page / 8] == (uint64_t)offset / page + j);
        const U filled = now();
        for (unsigned j = 0; j < length / page; ++j)
            CHECK(b[j * page / 8] == (uint64_t)offset / page + j);
        const U mapped = now();
        pmd = setting("vm.thp.file_pmd", 0, 0) - pmd;
        faults = setting("vm.user_faults", 0, 0) - faults;
        runs = setting("vm.cache_folio_pages", 0, 0) - runs;
        CHECK(mode == 2 || !pmd);
        promotions += pmd;
        printf(
            "vm file trial=%u mode=%u pmd=%llu pages=%llu faults=%llu fill_ns=%llu alias_ns=%llu\n",
            i / modes, mode, pmd, runs, faults, filled - start, mapped - filled);
        b[1] = 293;
        CHECK(a[1] != b[1]);
        volatile uint64_t* c = mmap(NULL, length, rw, MAP_SHARED, fd, offset);
        CHECK(c != MAP_FAILED);
        unsigned char vec[length / page];
        CHECK(!mincore((void*)c, length, vec));
        for (unsigned j = 0; j < length / page; ++j)
            CHECK(vec[j] & 1);
        c[1] = 527;
        c[span / 8] = 747;
        CHECK(!msync((void*)c, length, MS_SYNC) && !fsync(fd));
        CHECK(a[1] == 527 && b[1] == 293 && a[span / 8] == 747 && b[span / 8] == 747);
        if (i + 1 == trials * modes) {
            // Move a mix of a private COW page and borrowed cache pages.
            // The other mappings stay put while truncate revokes all aliases.
            void* dest = mmap(NULL, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(dest != MAP_FAILED);
            CHECK(mremap((void*)b, length, length, MREMAP_FIXED | MREMAP_MAYMOVE, dest) == dest);
            b = dest;
            CHECK(b[1] == 293 && b[span / 8] == 747);
            CHECK(!ftruncate(fd, offset + span + 1));
            CHECK(a[span / 8] == (747 & 255) && b[span / 8] == (747 & 255) && b[1] == 293);
            CHECK(!ftruncate(fd, offset + length));
            CHECK(a[span / 4] == 0 && b[span / 4] == 0 && c[span / 4] == 0);
        }
        CHECK(!munmap((void*)c, length) && !munmap((void*)b, length) && !munmap((void*)a, length));
    }
    CHECK(!close(fd));
    setting("vm.cache_folio_order", 1, order);
    setting("vm.thp.file", 1, file);
    CHECK(promotions);
}

// Exercise a real writable PT_LOAD on disk, then the same sequential
// pattern in a mapping that cannot accept even one 2 MiB translation.
static void zero_fill(unsigned trial, int automatic) {
    enum { length = 8 * span, medium = span / 4 };

    static unsigned char storage[length + span];
    unsigned char* bss = (void*)(((uintptr_t)storage + span - 1) & ~(uintptr_t)(span - 1));
    configure(modes[automatic ? 3 : 0]);
    CHECK(!madvise(bss, length, MADV_DONTNEED));
    U pmd = setting("vm.thp.faults", 0, 0);
    U begin = now();
    for (size_t i = 0; i < length; i += page) {
        CHECK(!bss[i]);
        bss[i] = 42;
    }
    U touch = now() - begin;
    pmd = setting("vm.thp.faults", 0, 0) - pmd;
    for (size_t i = 0; i < length; i += page)
        CHECK(bss[i] == 42);

    unsigned char* mapping =
        mmap(NULL, medium, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    U small = setting("vm.thp.small_faults", 0, 0), elapsed = 0;
    for (unsigned i = 0; i < length / medium; ++i) {
        CHECK(!madvise(mapping, medium, MADV_DONTNEED));
        begin = now();
        for (size_t j = 0; j < medium; j += page) {
            CHECK(!mapping[j]);
            mapping[j] = 17;
        }
        elapsed += now() - begin;
        for (size_t j = 0; j < medium; j += page)
            CHECK(mapping[j] == 17);
    }
    small = setting("vm.thp.small_faults", 0, 0) - small;
    CHECK(!munmap(mapping, medium));
    printf("VM zero-fill trial=%u auto=%d bss_ns=%llu pmd=%llu medium_ns=%llu small=%llu\n", trial,
           automatic, touch, pmd, elapsed, small);
    CHECK(automatic ? pmd && small : !pmd && !small);
}

int main(void) {
    const struct policy original = {"original",
                                    setting("vm.thp.enabled", 0, 0),
                                    setting("vm.thp.pmd_fault", 0, 0),
                                    setting("vm.thp.small_order", 0, 0),
                                    setting("vm.thp.background", 0, 0),
                                    0};
    const unsigned count = sizeof(modes) / sizeof(modes[0]);
    // Rotate first position to spread cold costs across variants.
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned j = 0; j < count; ++j) {
            const struct policy mode = modes[(i + j) % count];
            configure(mode);
            sample(i, 0, mode);
            sample(i, 1, mode);
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned contenders[] = {0, 2, 3};
        for (unsigned j = 0; j < 3; ++j)
            foreground(modes[contenders[(i + j) % 3]], i);
    }
    for (unsigned i = 0; i < 10; ++i)
        zero_fill(i / 2, (i + i / 2) & 1);
    configure(original);
    for (unsigned i = 0; i < 10; ++i)
        relocation(i / 2, (i + i / 2) & 1);
    for (unsigned i = 0; i < 10; ++i)
        shared_folios(i / 2, (i + i / 2) & 1);
    file_folios();
    puts("VM benchmark passed");
    return 0;
}
