// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_topology.hpp>
#include <kernel/cpu.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::x86::topology {
namespace {
OwnedArray<Group> domains;
size_t words;
bool ready = false;
}

void initialize() {
    OwnedArray<Description> rows;
    const auto count = smp::online_count();
    words = count / 64 + bool(count % 64);
    if (!words || count > SIZE_MAX / words || !rows.allocate(count) ||
        !domains.allocate(count * words))
        debug::panic("topology", "cannot allocate online CPU topology");
    for (unsigned i = 0; i < count; ++i)
        rows[i] = cpu_at({i}).topology;
    if (!groups(rows.data, domains.data, count, domains.size))
        debug::panic("topology", "invalid CPU identity set");
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < count; ++i) {
        for (size_t word = 0; word < words; ++word) {
            const auto& d = domains[i * words + word];
            if (!d.siblings && !d.llc)
                continue;
            KLOG(
                info, "topology",
                "CPU=%u APIC=%u siblings=%x LLC=%x level=%u bytes=%u core-known=%u cache-known=%u mask-base=%u",
                uint64_t(i), uint64_t(rows[i].apic), d.siblings, d.llc, uint64_t(rows[i].llc_level),
                rows[i].llc_bytes, uint64_t(d.core_known), uint64_t(d.cache_known),
                uint64_t(word * 64));
        }
    }
}

Group get(unsigned cpu, size_t word) {
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        return word == cpu / 64 ? Group{1ull << (cpu % 64), 1ull << (cpu % 64), false, false}
                                : Group{};
    return word < words && cpu < smp::online_count() ? domains[cpu * words + word] : Group{};
}
}
