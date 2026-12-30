// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/scheduler_placement.hpp>
#include <cassert>
#include <cstdio>
#include <random>

using namespace kernel::sched;

int main() {
    HandoffHistory history;
    assert(!history.begin(100, 5) && !history.begin(110, 5));
    assert(history.begin(120, 5) && history.active(137, 5));
    assert(!history.active(140, 0) && !history.active(141, 5));
    history.miss();
    assert(!history.begin(130, 5) && history.begin(140, 5));
    history.miss();
    for (unsigned i = 1; i <= 3; ++i)
        assert(!history.begin(140 + 10 * i, 5));
    assert(history.begin(180, 5));
    history.hit();
    assert(history.begin(190, 5));
    history.miss();
    assert(!history.begin(200, 5) && history.begin(210, 5));
    assert(!history.begin(1000, 5) && !history.begin(1001, 5));
    assert(history.begin(1002, 5) && !history.begin(990, 5));

    PlacementCpu cpus[] = {{1, 3}, {0, 3}, {0, 12}, {0, 12}};
    // A fully idle physical core wins over an idle sibling near the last CPU.
    assert(place(cpus, 4, 15, 3, 1) == 2);
    assert(place(cpus, 4, 3, 3, 1) == 1);
    cpus[1].load = cpus[2].load = cpus[3].load = 2;
    assert(place(cpus, 4, 15, 12, 3) == 3);
    cpus[2].load = cpus[3].load = 3;
    assert(place(cpus, 4, 15, 12, 3) == 0);
    // CPU 65 shares a core with CPU 0. CPU 128 is on a wholly idle core.
    PlacementCpu wide[129]{};
    wide[0].load = 1;
    const uint64_t eligible[]{0, 2, 1}, locality[]{0, 2, 0};
    auto wide_siblings = [](unsigned cpu, unsigned word) -> uint64_t {
        if (cpu == 65 && word == 0)
            return 1;
        return word == cpu / 64 ? 1ull << (cpu % 64) : 0;
    };
    assert(place(wide, 129, eligible, locality, 65, wide_siblings) == 128);
    wide[0].load = 0;
    assert(place(wide, 129, eligible, locality, 65, wide_siblings) == 65);
    auto high_partner = [](unsigned cpu) { return cpu == 128; };
    wide[65].load = wide[128].load = 2;
    assert(pair_on_tie(wide, 129, eligible, eligible, 0, 65, wide_siblings, high_partner) == 128);
    assert(pair_on_tie(wide, 129, eligible, locality, 0, 65, wide_siblings, high_partner) == 65);
    assert(pair_on_tie(wide, 129, locality, eligible, 0, 65, wide_siblings, high_partner) == 65);
    // Four busy physical cores, each with an open sibling. Process 42 is
    // running on CPU 4, so a new partner should select CPU 5 among the ties.
    PlacementCpu cores[8]{};
    for (unsigned cpu = 0; cpu < 8; ++cpu)
        cores[cpu] = {unsigned(!(cpu & 1)), 3ull << (cpu & ~1u)};
    auto partner = [](unsigned cpu) { return cpu == 5; };
    auto choose = [&](uint64_t allowed, uint64_t locality, unsigned previous, uint64_t llc) {
        auto best = place(cores, 8, allowed, locality, previous);
        return pair_on_tie(cores, 8, allowed, llc, previous, best, partner);
    };
    assert(choose(0xaa, 255, 0, 255) == 5);
    assert(choose(0xaa, 255, 7, 255) == 7); // Existing last CPU wins.
    assert(choose(0x8a, 255, 0, 255) == 1); // Affinity excludes CPU 5.
    assert(choose(0xaa, 15, 0, 15) == 1);   // Preserve the chosen LLC.
    cores[2].load = 0;
    assert(choose(0xaa, 255, 0, 255) == 3); // Whole idle core wins.
    cores[2].load = 1;
    for (unsigned cpu = 1; cpu < 8; cpu += 2)
        cores[cpu].load = 2;
    assert(choose(0xaa, 255, 0, 255) == 5); // Equal busy queues too.
    cores[5].load = 3;
    assert(choose(0xaa, 255, 0, 255) == 1);
    auto only_core_two_idle = [](unsigned cpu) { return cpu >= 2; };
    assert(prefer_idle_core(2, 1, 15, only_core_two_idle));
    assert(!prefer_idle_core(2, 1, 3, only_core_two_idle)); // Across LLCs.
    assert(!prefer_idle_core(1, 2, 15, only_core_two_idle));
    assert(!prefer_idle_core(3, 2, 15, only_core_two_idle)); // Preserve a tie.
    auto siblings = [&](unsigned cpu) { return cpus[cpu].siblings; };
    auto busy = [&](unsigned cpu) { return cpus[cpu].load > 0; };
    cpus[1].load = cpus[2].load = 0;
    // CPU 1 and CPU 129 share a core. Ignore self and offline padding.
    auto split_core = [](unsigned, unsigned word) -> uint64_t {
        return word == 0 ? 2 : word == 2 ? 6 : 0;
    };
    assert(any_sibling(1, 130, split_core, [](unsigned cpu) { return cpu == 129; }));
    assert(any_sibling(129, 130, split_core, [](unsigned cpu) { return cpu == 1; }));
    assert(!any_sibling(1, 130, split_core, [](unsigned cpu) { return cpu != 129; }));
    auto high_only = [](unsigned word) -> uint64_t { return word == 2 ? 2 : 0; };
    assert(idle_peer_core(130, high_only, split_core, [](unsigned) { return false; }) == 129);
    assert(idle_peer_core(130, high_only, split_core, [](unsigned i) { return i == 1; }) ==
           UINT32_MAX);
    // Both eligible logical CPUs have a busy sibling outside the allowed mask.
    assert(!busy(1) && any_cpu_busy(siblings(1) & ~(1ull << 1), busy));
    assert(!any_cpu_busy(siblings(0) & ~(1ull << 0), busy));
    assert(!any_cpu_busy(0, busy)); // Unknown or single-threaded core.
    assert(idle_peer_core(6, siblings, busy) == UINT32_MAX);
    cpus[3].load = 0;
    assert(idle_peer_core(6, siblings, busy) == 2);
    assert(idle_peer_core(0, siblings, busy) == UINT32_MAX);
    assert(idle_peer_core(6, [](unsigned) { return 0ull; }, busy) == UINT32_MAX);
    std::mt19937_64 random(902);
    for (unsigned i = 0; i < 10000; ++i) {
        for (auto& cpu : cpus)
            cpu.load = random() % 10;
        const auto allowed = 1 + random() % 15;
        const auto chosen = place(cpus, 4, allowed, random() & 15, random() % 4);
        assert(chosen < 4 && (allowed & (1ull << chosen)));
        unsigned minimum = UINT32_MAX;
        for (unsigned cpu = 0; cpu < 4; ++cpu)
            if ((allowed & (1ull << cpu)) && cpus[cpu].load < minimum)
                minimum = cpus[cpu].load;
        assert(cpus[chosen].load <= minimum + (minimum != 0));
    }
    // Prepared APs are eligible before the online prefix reaches them.
    PlacementCpu prepared[32]{};
    assert(place(prepared, 32, 1ull << 31, 0, 0) == 31);
    CacheGroup group;
    CacheGroup::Sample samples[4]{};
    auto sample = [&](unsigned cpu) -> auto& { return samples[cpu]; };
    const auto llcs = [](unsigned cpu, unsigned) -> uint64_t { return cpu < 2 ? 3 : 12; };
    assert(group.preferred_cpu() == UINT32_MAX);
    group.observe(2, 100000000, 50000000, 4, sample, llcs);
    assert(group.preferred_cpu() == 2);
    group.observe(0, 300000000, 50000000, 4, sample, llcs);
    assert(group.preferred_cpu() == 0); // Old LLC observations expired.
    group.reset();
    assert(group.preferred_cpu() == UINT32_MAX);
    group.observe(3, 500000000, 50000000, 4, sample, llcs);
    assert(group.preferred_cpu() == 2);
    CacheGroup::Sample large_samples[129]{};
    group.reset();
    group.observe(
        128, 700000000, 50000000, 129, [&](unsigned i) -> auto& { return large_samples[i]; },
        [](unsigned i, unsigned w) { return i / 64 == w ? 1ull << (i % 64) : 0ull; });
    assert(group.preferred_cpu() == 128);
    puts("Placement: idle cores, affinity, bounded locality penalty and group decay/reset passed");
}
