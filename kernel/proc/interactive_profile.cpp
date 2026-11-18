#include "internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/interactive_profile.hpp>

#if TUNIX_SCHED_WAKE_PROFILE
namespace kernel::thread::interactive {
struct Event {
    uint64_t sequence, ns, wake, dispatch;
    uint32_t phase, cpu;
};

struct alignas(64) CpuTrace {
    uint64_t written, dispatches, ipis, histogram[3][32];
    Event recent[256];
};

static_assert(sizeof(Event) == 40 && sizeof(CpuTrace) == 11072);

extern "C" {
[[gnu::used]] CpuTrace tunix_interactive_trace[x86::max_cpus]{};
}

void sent_ipi() {
    ++tunix_interactive_trace[x86::current_cpu().id.value].ipis;
}

void dispatched() {
    ++tunix_interactive_trace[x86::current_cpu().id.value].dispatches;
}

void event(uint64_t sequence, Phase phase) {
    if (!sequence)
        return;
    x86::IrqGuard guard;
    const auto cpu = x86::current_cpu().id.value;
    auto& trace = tunix_interactive_trace[cpu];
    const auto* t = current();
    trace.recent[trace.written++ % 256] = {
        sequence, clock::now(), t ? t->profile_wake : 0, t ? t->profile_dispatch : 0, phase, cpu};
}

void latency(Delay delay, uint64_t ns) {
    const auto log = ns ? 63u - unsigned(__builtin_clzll(ns)) : 0;
    ++tunix_interactive_trace[x86::current_cpu().id.value].histogram[delay][log < 32 ? log : 31];
}
}
#endif
