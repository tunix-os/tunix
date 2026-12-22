// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <tunix/sync.h>
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
extern "C" int __tunix_mwaitx(uint32_t*, uint32_t, uint32_t);

namespace {
void check(bool ok) {
    if (!ok) {
        const char message[] = "wait-test: FAILED\n";
        write(2, message, sizeof(message) - 1);
        _exit(95);
    }
}

void text(const char* s) {
    write(1, s, strlen(s));
}

void number(uint64_t n) {
    char buffer[24];
    unsigned end = sizeof(buffer), begin = end;
    do {
        buffer[--begin] = '0' + n % 10;
        n /= 10;
    } while (n);
    write(1, buffer + begin, end - begin);
}

uint64_t stamp(unsigned& cpu) {
    uint32_t low, high;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
    return (uint64_t(high) << 32) | low;
}

uint64_t median(uint64_t* values, unsigned count) {
    check(count != 0);
    for (unsigned i = 1; i < count; ++i) {
        const auto value = values[i];
        unsigned j = i;
        while (j && values[j - 1] > value) {
            values[j] = values[j - 1];
            --j;
        }
        values[j] = value;
    }
    return values[count / 2];
}

alignas(64) uint32_t word;
alignas(64) uint32_t request;
alignas(64) uint32_t complete;
uint64_t delay_ticks;
unsigned writer_cpu;

void* writer(void*) {
    for (unsigned sequence = 1; sequence <= 256; ++sequence) {
        while (__atomic_load_n(&request, __ATOMIC_ACQUIRE) != sequence)
            asm volatile("pause" ::: "memory");
        unsigned cpu;
        const auto start = stamp(cpu);
        while (stamp(cpu) - start < delay_ticks)
            asm volatile("pause" ::: "memory");
        writer_cpu = cpu;
        __atomic_store_n(&word, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&complete, sequence, __ATOMIC_RELEASE);
    }
    return nullptr;
}
}

extern "C" void wait_tests() {
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0));
    text("wait-test cpuid=");
    number(info.features);
    text(" usable=");
    number(tunix_sync_usable_waits());
    text("\n");
    if (!(tunix_sync_usable_waits() & TU_WAIT_MWAITX)) {
        text("wait-test: MWAITX unavailable\n");
        return;
    }
    // Longer test-only budgets distinguish genuine waiting from NOP emulation.
    // Production policy still caps every attempt at 4096 ticks / 500 ns.
    uint64_t samples[256];
    uint64_t timer_median = 0;
    const unsigned budgets[] = {4096, 65536, 262144};
    for (unsigned budget : budgets) {
        unsigned valid = 0;
        for (unsigned i = 0; i < 256; ++i) {
            unsigned before, after;
            const auto start = stamp(before);
            check(__tunix_mwaitx(&word, 0, budget));
            const auto elapsed = stamp(after) - start;
            if (before == after)
                samples[valid++] = elapsed;
        }
        const auto result = median(samples, valid);
        if (budget == 262144)
            timer_median = result;
        text("wait-test timer budget=");
        number(budget);
        text(" median_ticks=");
        number(result);
        text(" samples=");
        number(valid);
        text("\n");
    }
    if (info.cpus > 1) {
        // Producer delays after the request so that most stores happen after
        // the production helper arms MONITORX. Retain only different-vCPU,
        // non-migrating observations that actually saw the store on return.
        // Interrupt/spurious returns are legal and are reported, not failures.
        delay_ticks = info.tsc_hz / 50000; // 20 us, versus ~77 us timer here.
        pthread_t thread;
        check(!pthread_create(&thread, nullptr, writer, nullptr));
        unsigned valid = 0;
        for (unsigned i = 1; i <= 256; ++i) {
            __atomic_store_n(&word, 0u, __ATOMIC_RELEASE);
            unsigned before, after;
            const auto start = stamp(before);
            __atomic_store_n(&request, i, __ATOMIC_RELEASE);
            check(__tunix_mwaitx(&word, 0, 262144));
            const auto elapsed = stamp(after) - start;
            const bool changed = __atomic_load_n(&word, __ATOMIC_ACQUIRE) != 0;
            while (__atomic_load_n(&complete, __ATOMIC_ACQUIRE) != i)
                asm volatile("pause" ::: "memory");
            if (changed && before == after && before != writer_cpu)
                samples[valid++] = elapsed;
        }
        check(!pthread_join(thread, nullptr));
        text("wait-test store samples=");
        number(valid);
        text(" median_ticks=");
        number(valid ? median(samples, valid) : 0);
        text(" timer_median_ticks=");
        number(timer_median);
        text("\n");
    }
    word = 1;
    unsigned valid = 0;
    for (unsigned i = 0; i < 256; ++i) {
        unsigned before, after;
        const auto start = stamp(before);
        check(__tunix_mwaitx(&word, 0, 262144));
        const auto elapsed = stamp(after) - start;
        if (before == after)
            samples[valid++] = elapsed;
    }
    text("wait-test prechanged median_ticks=");
    number(median(samples, valid));
    text("\n");
    word = 0;
    // QMP runner snapshots KVM's per-vCPU exit counters across this burst.
    // Include a grace period on each side so host polling cannot miss it.
    text("wait-test: exit burst begin iterations=1000000\n");
    const timespec grace{0, 200000000};
    nanosleep(&grace, nullptr);
    for (unsigned i = 0; i < 1000000; ++i)
        check(__tunix_mwaitx(&word, 0, 4096));
    text("wait-test: exit burst end\n");
    nanosleep(&grace, nullptr);
    text("userspace: MWAITX instruction tests passed\n");
}
#endif
