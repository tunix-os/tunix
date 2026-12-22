// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/boot_cpu_array.hpp>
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

// The debugger reads guest physical memory. Publish the actual backing of each
// row once, before AP startup, so heap pages need no physical contiguity.
struct alignas(memory::page_size) ProfileRow {
    uint64_t next, pages[3];
    uint64_t unsafe_return_ns;
    uint64_t kicks[3];
    alignas(64) WakeSample wakes[2];
    CpuTrace trace;
};

static_assert(sizeof(ProfileRow) == 3 * memory::page_size && offsetof(ProfileRow, wakes) == 64 &&
              offsetof(ProfileRow, trace) == 128);

static BootCpuArray<ProfileRow> rows;
extern "C" {
[[gnu::used]] uint64_t tunix_profile_head;
}

bool prepare(size_t aps) {
    if (!rows.prepare(aps))
        return false;
    uint64_t* link = &tunix_profile_head;
    for (size_t cpu = 0; cpu < rows.size(); ++cpu) {
        auto& row = rows[cpu];
        for (size_t p = 0; p < sizeof(row) / memory::page_size; ++p) {
            memory::Mapping mapping;
            if (!memory::query({uintptr_t(&row) + p * memory::page_size}, mapping))
                return false;
            row.pages[p] = mapping.physical.value;
        }
        *link = row.pages[0];
        link = &row.next;
    }
    return true;
}

WakeSample& wake_sample(bool timed) {
    return rows[x86::current_cpu().id.value].wakes[timed];
}

#if TUNIX_KEY_LATENCY_PROFILE
void unsafe_return() {
    auto& stamp = rows[x86::current_cpu().id.value].unsafe_return_ns;
    if (!stamp)
        stamp = clock::now();
}

uint64_t take_unsafe_return() {
    auto& stamp = rows[x86::current_cpu().id.value].unsafe_return_ns;
    const auto seen = stamp;
    stamp = 0;
    return seen;
}
#endif

void sent_ipi() {
    ++rows[x86::current_cpu().id.value].trace.ipis;
}

void kick(Kick kind) {
    ++rows[x86::current_cpu().id.value].kicks[unsigned(kind)];
}

void dispatched() {
    ++rows[x86::current_cpu().id.value].trace.dispatches;
}

void event(uint64_t sequence, Phase phase, uint64_t observed_ns) {
    if (!sequence)
        return;
    x86::IrqGuard guard;
    const auto cpu = x86::current_cpu().id.value;
    auto& trace = rows[cpu].trace;
    const auto* t = current();
#if TUNIX_SCHED_EEVDF && TUNIX_KEY_LATENCY_PROFILE
    // Associate the first fair-policy decision with the report consumed by
    // this dispatch. A running consumer or idle direct pick may lack a check.
    if (phase == input_fetch && t && t->profile_placed && t->profile_wake <= t->profile_placed &&
        t->profile_placed <= t->profile_dispatch) {
        trace.recent[trace.written++ % 256] = {
            sequence,          t->profile_placed,
            t->identity.value, (uint64_t(t->profile_dispatch_cpu) << 32) | t->profile_destination,
            input_placement,   cpu};
        if (t->profile_unsafe_return >= t->profile_placed &&
            t->profile_unsafe_return <= t->profile_dispatch)
            trace.recent[trace.written++ % 256] = {sequence,
                                                   t->profile_unsafe_return,
                                                   t->profile_wake,
                                                   t->profile_dispatch,
                                                   input_unsafe_return,
                                                   cpu};
        const auto decision = t->fair.wake_decision_ns;
        if (decision >= t->profile_placed && decision <= t->profile_dispatch) {
            const Phase reasons[] = {input_selected,  input_deferred,   input_idle,
                                     input_protected, input_ineligible, input_deadline,
                                     input_realtime};
            trace.recent[trace.written++ % 256] = {sequence,
                                                   decision,
                                                   t->profile_wake,
                                                   t->profile_dispatch,
                                                   reasons[unsigned(t->fair.wake_decision)],
                                                   cpu};
        }
    }
#endif
    trace.recent[trace.written++ % 256] = {sequence,
                                           observed_ns ? observed_ns : clock::now(),
                                           t ? t->profile_wake : 0,
                                           t ? t->profile_dispatch : 0,
                                           phase,
                                           cpu};
}

void latency(Delay delay, uint64_t ns) {
    const auto log = ns ? 63u - unsigned(__builtin_clzll(ns)) : 0;
    ++rows[x86::current_cpu().id.value].trace.histogram[delay][log < 32 ? log : 31];
}
}
#endif
