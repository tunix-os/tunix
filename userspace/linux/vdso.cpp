// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// The kernel maps this freestanding ELF into Linux workers only. All pointers
// are caller pointers. No dynamic relocations, native TCB, libc or writable
// global storage. Unsupported clocks and unqualified TSCs use the Linux ABI.
#include "../libc/read_clock.hpp"

extern "C" [[gnu::visibility("hidden")]] const tunix::clock::Page clock_publication;

namespace {
long fallback(long number, uintptr_t a, uintptr_t b) {
    asm volatile("syscall" : "+a"(number) : "D"(a), "S"(b) : "rcx", "r11", "memory", "cc");
    return number;
}

struct Time {
    long seconds;
    long fraction;
};

constexpr uint64_t billion = 1000000000;
} // namespace

extern "C" long __vdso_clock_gettime(int id, Time* output) {
    uint64_t ns;
    if ((unsigned(id) > 1 && id != 7) || !tunix::clock::sample(&clock_publication, id == 0, ns))
        return fallback(228, id, uintptr_t(output));
    *output = {long(ns / billion), long(ns % billion)};
    return 0;
}

extern "C" long __vdso_gettimeofday(Time* output, void* zone) {
    uint64_t ns;
    if (zone || !tunix::clock::sample(&clock_publication, true, ns))
        return fallback(96, uintptr_t(output), uintptr_t(zone));
    if (output)
        *output = {long(ns / billion), long(ns % billion / 1000)};
    return 0;
}

extern "C" long __vdso_time(long* output) {
    uint64_t ns;
    if (!tunix::clock::sample(&clock_publication, true, ns))
        return fallback(201, uintptr_t(output), 0);
    const long seconds = long(ns / billion);
    if (output)
        *output = seconds;
    return seconds;
}

extern "C" int __vdso_getcpu(unsigned* cpu, unsigned* node, void*) {
    // Only a qualified time source promises a dense TSC_AUX processor ID.
    if (!(__atomic_load_n(&clock_publication.flags, __ATOMIC_ACQUIRE) &
          tunix::clock::qualified_tsc))
        return int(fallback(309, uintptr_t(cpu), uintptr_t(node)));
    if (cpu)
        *cpu = tunix::clock::stamp().cpu;
    if (node)
        *node = 0; // The worker ABI currently exposes one memory allocation domain.
    return 0;
}
