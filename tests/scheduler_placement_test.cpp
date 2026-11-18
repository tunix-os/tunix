#include <kernel/scheduler_placement.hpp>
#include <cassert>
#include <cstdio>
#include <random>

using namespace kernel::sched;

int main() {
    PlacementCpu cpus[] = {{1, 3}, {0, 3}, {0, 12}, {0, 12}};
    // A fully idle physical core wins over an idle sibling near the last CPU.
    assert(place(cpus, 4, 15, 3, 1) == 2);
    assert(place(cpus, 4, 3, 3, 1) == 1);
    cpus[1].load = cpus[2].load = cpus[3].load = 2;
    assert(place(cpus, 4, 15, 12, 3) == 3);
    cpus[2].load = cpus[3].load = 3;
    assert(place(cpus, 4, 15, 12, 3) == 0);
    auto siblings = [&](unsigned cpu) { return cpus[cpu].siblings; };
    auto busy = [&](unsigned cpu) { return cpus[cpu].load > 0; };
    cpus[1].load = cpus[2].load = 0;
    // Both eligible logical CPUs have a busy sibling outside the allowed mask.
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
    CacheGroup<4> group;
    const auto llcs = [](unsigned cpu) -> uint64_t { return cpu < 2 ? 3 : 12; };
    assert(!group.preferred());
    group.observe(2, 100000000, 50000000, llcs);
    assert(group.preferred() == 12);
    group.observe(0, 300000000, 50000000, llcs);
    assert(group.preferred() == 3); // Old LLC observations expired.
    group.reset();
    assert(!group.preferred());
    group.observe(3, 500000000, 50000000, llcs);
    assert(group.preferred() == 12);
    puts("Placement: idle cores, affinity, bounded locality penalty and group decay/reset passed");
}
