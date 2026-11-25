#pragma once
#include <stdint.h>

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
    tcp_acks, tcp_sack_acks, tcp_credit_bytes, tcp_data, tcp_gaps, tcp_handoff_drops,
    tcp_direct_reads, tcp_direct_read_bytes, tcp_broker_reads, tcp_broker_read_bytes,
    tcp_window_bytes, tcp_window_batches,
    tcp_drop_pool, tcp_drop_lane, tcp_drop_size,
    rx_bank_grows, rx_bank_trims, rx_bank_refusals,
    tcp_nic_same_owner, tcp_nic_cross_owner, tcp_deferred, tcp_retried,
    tcp_tx_trains, tcp_tx_segments,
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
                                             "net.profile_tcp_acks", "net.profile_tcp_sack_acks",
                                             "net.profile_tcp_credit_bytes", "net.profile_tcp_data",
                                             "net.profile_tcp_gaps", "net.profile_tcp_handoff_drops",
                                             "net.profile_tcp_direct_reads", "net.profile_tcp_direct_read_bytes",
                                             "net.profile_tcp_broker_reads", "net.profile_tcp_broker_read_bytes",
                                             "net.profile_tcp_window_bytes", "net.profile_tcp_window_batches",
                                             "net.profile_tcp_drop_pool", "net.profile_tcp_drop_lane",
                                             "net.profile_tcp_drop_size", "net.profile_rx_bank_grows",
                                             "net.profile_rx_bank_trims", "net.profile_rx_bank_refusals",
                                             "net.profile_tcp_nic_same_owner",
                                             "net.profile_tcp_nic_cross_owner",
                                             "net.profile_tcp_deferred", "net.profile_tcp_retried",
                                             "net.profile_tcp_tx_trains", "net.profile_tcp_tx_segments"};

/** Storage indexed by Metric. Workers mutate local copies; dispatcher-visible
 * copies publish each scalar atomically at the end of a completed turn. */
struct Counters {
    uint64_t values[count]{};
};

/// Borrowed by nested clock/transport calls only during this thread's owner turn.
inline thread_local Counters* active;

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
