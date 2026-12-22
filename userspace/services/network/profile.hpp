// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <time.h>

namespace network::profile {
/** Optional owner-local instrumentation. TSC intervals include descheduling;
 * samples crossing CPUs are discarded, so ticks are not CPU-cycle accounting.
 * Published counters are independent atomic samples, not a coherent snapshot.
 */
enum Metric : unsigned {
    turns,
    clocks,
    clock_ticks,
    control_ticks,
    transport_ticks,
    direct_ticks,
    maintenance_ticks,
    wait_ticks,
    hints,
    waits,
    migrations,
    rx_frames,
    tx_frames,
    kicks,
    nic_wakes,
    rx_batches,
    rx_credit_batches,
    tx_pressure,
    direct_wakes,
    direct_wake_ticks,
    readiness_calls,
    readiness_ticks,
    tcp_acks,
    tcp_sack_acks,
    tcp_credit_bytes,
    tcp_data,
    tcp_gaps,
    tcp_handoff_drops,
    tcp_direct_reads,
    tcp_direct_read_bytes,
    tcp_broker_reads,
    tcp_broker_read_bytes,
    tcp_window_bytes,
    tcp_window_batches,
    tcp_drop_pool,
    tcp_drop_lane,
    tcp_drop_size,
    rx_bank_grows,
    rx_bank_trims,
    rx_bank_refusals,
    tcp_nic_same_owner,
    tcp_nic_cross_owner,
    tcp_deferred,
    tcp_retried,
    tcp_tx_trains,
    tcp_tx_segments,
    tcp_peer_batches,
    tcp_peer_segments,
    tcp_peer_outputs,
    tcp_peer_credit_hints,
    packet_retire_hints,
    ingress_peer_notices,
    other_peer_notices,
    kernel_parked_waits,
    kernel_wait_calls,
    kernel_wake_calls,
    tcp_peer_publish_ticks,
    tcp_peer_consume_ticks,
    peer_publish_samples,
    peer_publish_cpu_ns,
    peer_publish_clock_ns,
    peer_consume_samples,
    peer_consume_cpu_ns,
    peer_consume_clock_ns,
    worker_wait_samples,
    worker_wait_cpu_ns,
    worker_wait_clock_ns,
    worker_notify_samples,
    worker_notify_cpu_ns,
    worker_notify_clock_ns,
    wait_changed_scan,
    wait_briefs,
    wait_changed_after_brief,
    wait_phase_samples,
    wait_scan_ns,
    wait_brief_ns,
    wait_rescan_arm_ns,
    wait_syscall_ns,
    wait_disarm_ns,
    wait_syscall_samples,
    wait_phase_clock_ns,
    wait_kernel_samples,
    wait_setup_ns,
    wait_retirement_ns,
    wait_kernel_clock_ns,
    count
};

inline constexpr const char* names[count] = {"net.profile_turns",
                                             "net.profile_clocks",
                                             "net.profile_clock_ticks",
                                             "net.profile_control_ticks",
                                             "net.profile_transport_ticks",
                                             "net.profile_direct_ticks",
                                             "net.profile_maintenance_ticks",
                                             "net.profile_wait_ticks",
                                             "net.profile_hints",
                                             "net.profile_waits",
                                             "net.profile_migrations",
                                             "net.profile_rx_frames",
                                             "net.profile_tx_frames",
                                             "net.profile_kicks",
                                             "net.profile_nic_wakes",
                                             "net.profile_rx_batches",
                                             "net.profile_rx_credit_batches",
                                             "net.profile_tx_pressure",
                                             "net.profile_direct_wakes",
                                             "net.profile_direct_wake_ticks",
                                             "net.profile_readiness_calls",
                                             "net.profile_readiness_ticks",
                                             "net.profile_tcp_acks",
                                             "net.profile_tcp_sack_acks",
                                             "net.profile_tcp_credit_bytes",
                                             "net.profile_tcp_data",
                                             "net.profile_tcp_gaps",
                                             "net.profile_tcp_handoff_drops",
                                             "net.profile_tcp_direct_reads",
                                             "net.profile_tcp_direct_read_bytes",
                                             "net.profile_tcp_broker_reads",
                                             "net.profile_tcp_broker_read_bytes",
                                             "net.profile_tcp_window_bytes",
                                             "net.profile_tcp_window_batches",
                                             "net.profile_tcp_drop_pool",
                                             "net.profile_tcp_drop_lane",
                                             "net.profile_tcp_drop_size",
                                             "net.profile_rx_bank_grows",
                                             "net.profile_rx_bank_trims",
                                             "net.profile_rx_bank_refusals",
                                             "net.profile_tcp_nic_same_owner",
                                             "net.profile_tcp_nic_cross_owner",
                                             "net.profile_tcp_deferred",
                                             "net.profile_tcp_retried",
                                             "net.profile_tcp_tx_trains",
                                             "net.profile_tcp_tx_segments",
                                             "net.profile_tcp_peer_batches",
                                             "net.profile_tcp_peer_segments",
                                             "net.profile_tcp_peer_outputs",
                                             "net.profile_tcp_peer_credit_hints",
                                             "net.profile_packet_retire_hints",
                                             "net.profile_ingress_peer_notices",
                                             "net.profile_other_peer_notices",
                                             "net.profile_kernel_parked_waits",
                                             "net.profile_kernel_wait_calls",
                                             "net.profile_kernel_wake_calls",
                                             "net.profile_tcp_peer_publish_ticks",
                                             "net.profile_tcp_peer_consume_ticks",
                                             "net.profile_peer_publish_samples",
                                             "net.profile_peer_publish_cpu_ns",
                                             "net.profile_peer_publish_clock_ns",
                                             "net.profile_peer_consume_samples",
                                             "net.profile_peer_consume_cpu_ns",
                                             "net.profile_peer_consume_clock_ns",
                                             "net.profile_worker_wait_samples",
                                             "net.profile_worker_wait_cpu_ns",
                                             "net.profile_worker_wait_clock_ns",
                                             "net.profile_worker_notify_samples",
                                             "net.profile_worker_notify_cpu_ns",
                                             "net.profile_worker_notify_clock_ns",
                                             "net.profile_wait_changed_scan",
                                             "net.profile_wait_briefs",
                                             "net.profile_wait_changed_after_brief",
                                             "net.profile_wait_phase_samples",
                                             "net.profile_wait_scan_ns",
                                             "net.profile_wait_brief_ns",
                                             "net.profile_wait_rescan_arm_ns",
                                             "net.profile_wait_syscall_ns",
                                             "net.profile_wait_disarm_ns",
                                             "net.profile_wait_syscall_samples",
                                             "net.profile_wait_phase_clock_ns",
                                             "net.profile_wait_kernel_samples",
                                             "net.profile_wait_setup_ns",
                                             "net.profile_wait_retirement_ns",
                                             "net.profile_wait_kernel_clock_ns"};

/** Storage indexed by Metric. Workers mutate local copies; dispatcher-visible
 * copies publish each scalar atomically at the end of a completed turn. */
struct Counters {
    uint64_t values[count]{};
};

/// Borrowed by nested clock/transport calls only during this thread's owner turn.
inline thread_local Counters* active;

/** Sample one in 256 calls per worker and measured path. The thread clock
 * excludes time descheduled. Publish adjacent empty clock-pair costs so callers
 * can correct the aggregate without clipping noise in individual samples. */
class CpuSample {
    Metric samples_;
    uint64_t before_{}, start_{};

    static uint64_t now() {
        timespec ts{};
        return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)
                   ? 0
                   : uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
    }

public:
    CpuSample(Metric samples, bool enabled) : samples_(samples) {
        if (!enabled)
            return;
        static thread_local unsigned sequence[4];
        if (++sequence[(samples - peer_publish_samples) / 3] % 256)
            return;
        before_ = now();
        start_ = now();
    }

    ~CpuSample() {
        if (!start_)
            return;
        const auto end = now();
        if (!before_ || before_ > start_ || start_ > end)
            return;
        ++active->values[samples_];
        active->values[samples_ + 1] += end - start_;
        active->values[samples_ + 2] += start_ - before_;
    }
};

struct Stamp {
    uint64_t tick;
    unsigned cpu;
};

inline Stamp stamp() {
    unsigned low, high, cpu;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
    return {(uint64_t(high) << 32) | low, cpu};
}

inline void elapsed(Counters& c, Metric metric, Stamp begin, Stamp end) {
    if (begin.cpu == end.cpu && end.tick >= begin.tick)
        c.values[metric] += end.tick - begin.tick;
    else
        ++c.values[migrations];
}

/** One worker owns local counters; the dispatcher only reads published copies.
 * Disabled turns perform no timestamp reads or counter publication. */
class Turn {
    Counters* local_;
    Counters& published_;
    Stamp begin_{};
    Metric phase_ = control_ticks;

public:
    Turn(bool enabled, Counters& local, Counters& published)
        : local_(enabled ? &local : nullptr), published_(published) {
        active = local_;
        if (local_) {
            ++local_->values[turns];
            begin_ = stamp();
        }
    }

    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;

    void phase(Metric next) {
        if (!local_)
            return;
        const auto end = stamp();
        elapsed(*local_, phase_, begin_, end);
        begin_ = end;
        phase_ = next;
    }

    ~Turn() {
        if (local_) {
            elapsed(*local_, phase_, begin_, stamp());
            for (unsigned i = 0; i < count; ++i)
                __atomic_store_n(&published_.values[i], local_->values[i], __ATOMIC_RELAXED);
        }
        active = nullptr;
    }
};
}
