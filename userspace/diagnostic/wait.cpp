// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/sync.h>
#include <pthread.h>
#include <stdio.h>

namespace {
constexpr unsigned rounds = 128;
// Separate monitor, request and completion lines: protocol traffic must not
// itself trigger the cache line under test.
alignas(64) uint32_t word;
alignas(64) uint32_t request;
alignas(64) uint32_t done;
alignas(64) uint32_t stop;
uint64_t writer_stamp, writer_finished, frequency;
unsigned writer_before, writer_after, writer_final;

uint64_t stamp(unsigned& cpu) {
    uint32_t a, d;
    asm volatile("rdtscp; lfence" : "=a"(a), "=d"(d), "=c"(cpu)::"memory");
    return uint64_t(a) | uint64_t(d) << 32;
}

uint64_t ticks() {
    unsigned cpu;
    return stamp(cpu);
}

uint64_t median(uint64_t* data, unsigned count) {
    for (unsigned i = 1; i < count; ++i) {
        const auto value = data[i];
        unsigned j = i;
        while (j && data[j - 1] > value) {
            data[j] = data[j - 1];
            --j;
        }
        data[j] = value;
    }
    return count ? data[count / 2] : 0;
}

void report(const char* mode, unsigned count, uint64_t value, unsigned capped) {
    char line[192];
    const int n =
        snprintf(line, sizeof(line), "waitpkg: %s samples=%u median-ticks=%llu os-cap=%u\r\n", mode,
                 count, (unsigned long long)value, capped);
    if (n > 0 && size_t(n) < sizeof(line))
        write(1, line, size_t(n));
}

// This probe retains CF, unlike the production helper. CF reports an OS-limit
// expiration, not store delivery; a zero CF alone proves neither sleep nor wake.
struct Sample {
    uint64_t start, end;
    unsigned before, after;
    bool entered, capped;
};

Sample attempt(unsigned budget, bool expired, unsigned sequence = 0) {
    Sample s{};
    asm volatile("umonitor %0" ::"r"(&word) : "memory");
    s.start = stamp(s.before);
    if (sequence)
        __atomic_store_n(&request, sequence, __ATOMIC_RELEASE);
    if (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == 0) {
        const auto deadline = expired ? s.start - 1 : s.start + budget;
        unsigned char carry;
        asm volatile("umwait %%ecx; setc %0"
                     : "=qm"(carry)
                     : "a"(uint32_t(deadline)), "d"(uint32_t(deadline >> 32)), "c"(0)
                     : "cc", "memory");
        s.capped = carry;
        s.entered = true;
    }
    s.end = stamp(s.after);
    return s;
}

void* writer(void*) {
    unsigned sequence = 0;
    auto limit = ticks() + frequency; // Bound protocol failure independently of peers.
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        const auto next = __atomic_load_n(&request, __ATOMIC_ACQUIRE);
        if (next != sequence) {
            sequence = next;
            const auto start = stamp(writer_before);
            // ~1.25 us on N100: after UMONITOR, before the 4096-tick OS cap.
            while (ticks() - start < 1024)
                asm volatile("pause");
            writer_stamp = stamp(writer_after);
            __atomic_store_n(&word, 1u, __ATOMIC_RELEASE);
            // Qualify a completed store, not just an intent timestamp. The
            // fence makes the store globally visible before its final stamp.
            asm volatile("mfence" ::: "memory");
            writer_finished = stamp(writer_final);
            __atomic_store_n(&done, sequence, __ATOMIC_RELEASE);
            limit = ticks() + frequency;
        } else if (ticks() >= limit) {
            __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
            break;
        } else {
            asm volatile("pause");
        }
    }
    return nullptr;
}
}

extern "C" void diagnostic_waitpkg() {
    tunix_wait_info info{};
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0) ||
        info.version != 1 || info.bytes != sizeof(info) || !info.tsc_hz ||
        !(tunix_sync_usable_waits() & TU_WAIT_WAITPKG)) {
        puts("waitpkg: SKIPPED (common clock or CPL3 execution unavailable)\r");
        fflush(stdout);
        return;
    }
    frequency = info.tsc_hz;
    uint64_t data[rounds];
    uint64_t medians[4]{};
    unsigned counts[4]{}, caps[4]{};
    const char* modes[] = {"expired", "deadline-1024", "deadline-4096", "os-limit-65536"};
    const unsigned budgets[] = {0, 1024, 4096, 65536};
    // Long requested deadlines exercise the existing OS cap; they never alter it.
    for (unsigned mode = 0; mode < 4; ++mode) {
        for (unsigned i = 0; i < rounds; ++i) {
            const auto s = attempt(budgets[mode], mode == 0);
            if (s.before == s.after && s.end >= s.start && s.entered) {
                data[counts[mode]++] = s.end - s.start;
                caps[mode] += s.capped;
            }
        }
        medians[mode] = median(data, counts[mode]);
        report(modes[mode], counts[mode], medians[mode], caps[mode]);
    }
    word = 1;
    unsigned prechanged = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        const auto s = attempt(4096, false);
        if (!s.entered && s.before == s.after && s.end >= s.start)
            data[prechanged++] = s.end - s.start;
    }
    report("prechanged", prechanged, median(data, prechanged), 0);
    word = 0;
    unsigned accepted = 0, observed = 0, early = 0;
    bool joined = false;
    if (info.cpus > 1) {
        pthread_t peer;
        if (!pthread_create(&peer, nullptr, writer, nullptr)) {
            for (unsigned i = 1; i <= rounds; ++i) {
                __atomic_store_n(&word, 0u, __ATOMIC_RELEASE);
                const auto s = attempt(4096, false, i);
                const bool changed = __atomic_load_n(&word, __ATOMIC_ACQUIRE) != 0;
                const auto limit = ticks() + frequency / 10; // 100 ms per handshake.
                while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != i &&
                       !__atomic_load_n(&stop, __ATOMIC_ACQUIRE) && ticks() < limit)
                    asm volatile("pause");
                if (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != i)
                    break;
                // The completion acquire publishes the writer's timestamps/CPU IDs.
                if (s.entered && s.before == s.after && writer_before == writer_after &&
                    writer_after == writer_final && s.before != writer_after && s.end >= s.start) {
                    ++accepted;
                    if (changed && writer_stamp >= s.start && writer_finished <= s.end &&
                        writer_finished >= writer_stamp && !s.capped) {
                        data[observed++] = s.end - s.start;
                        early += s.end - s.start < medians[2];
                    }
                }
            }
            __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
            joined = pthread_join(peer, nullptr) == 0;
        }
    }
    report("cross-core-store", observed, median(data, observed), 0);
    printf("waitpkg: cross-core=%u early=%u joined=%u\r\n", accepted, early, unsigned(joined));
    // Spurious returns are architectural. Require aggregate evidence, never
    // pretend a single return proves physical C-state residency or power saving.
    const bool timer = counts[0] >= 96 && counts[1] >= 96 && counts[2] >= 96 && counts[3] >= 96 &&
                       medians[1] > medians[0] && medians[2] > medians[1] && caps[3] >= 64 &&
                       medians[3] < 16384 && prechanged >= 96;
    const bool store = joined && accepted >= 64 && observed >= 32 && early >= 32;
    printf("waitpkg: timing=%s store-wake=%s result=%s\r\n", timer ? "passed" : "inconclusive",
           store ? "passed" : "inconclusive", timer && store ? "PASSED" : "INCONCLUSIVE");
    fflush(stdout);
}
