// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

// Private profiling image symbols. The key benchmark reads aligned input
// cursors around a quiet interval. Other bulk snapshots may pause the guest.
// The separate KEY_LATENCY_PROFILE image records raw PS/2 scan bytes.
#if TUNIX_SCHED_WAKE_PROFILE
namespace kernel::thread::interactive {
enum Phase : uint32_t {
    report,
    input_fetch,
    publication,
    consumption,
    output,
    ps2_byte,
    input_selected,
    input_deferred,
    seat_send,
    seat_recv,
    ps2_report,
    input_placement,
    input_idle,
    input_protected,
    input_ineligible,
    input_deadline,
    input_realtime,
    input_unsafe_return
};

enum Delay : unsigned { expiry_irq, deferred_delivery, wake_dispatch };

struct WakeSample {
    uint64_t total, movable, busy_owner, idle_core;
};

bool prepare(size_t aps);
WakeSample& wake_sample(bool timed);
#if TUNIX_KEY_LATENCY_PROFILE
void unsafe_return();
uint64_t take_unsafe_return();
#endif
void sent_ipi();
enum class Kick : unsigned { local, outstanding, timer };
void kick(Kick);
void dispatched();
void event(uint64_t sequence, Phase phase, uint64_t observed_ns = 0);
void latency(Delay delay, uint64_t ns); // Owner CPU, IF clear.
}
#endif
