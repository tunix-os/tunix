#include <kernel/cpu_topology.hpp>
#include <kernel/cpu.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>

namespace kernel::x86::topology {
namespace {
Group domains[max_cpus];
bool ready = false;
}

void initialize() {
    Description rows[max_cpus];
    const auto count = smp::online_count();
    for (unsigned i = 0; i < count; ++i)
        rows[i] = cpu_at({i}).topology;
    if (!groups(rows, domains, count))
        debug::panic("topology", "invalid CPU identity set");
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < count; ++i) {
        const auto& d = domains[i];
        KLOG(info, "topology",
             "CPU=%u APIC=%u siblings=%x LLC=%x level=%u bytes=%u core-known=%u cache-known=%u",
             uint64_t(i), uint64_t(rows[i].apic), d.siblings, d.llc, uint64_t(rows[i].llc_level),
             rows[i].llc_bytes, uint64_t(d.core_known), uint64_t(d.cache_known));
    }
}

Group get(unsigned cpu) {
    if (cpu >= max_cpus)
        return {};
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        return {1ull << cpu, 1ull << cpu, false, false};
    return domains[cpu];
}
}
