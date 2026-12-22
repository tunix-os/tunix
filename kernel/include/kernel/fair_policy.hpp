// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/fair_account.hpp>
#include <kernel/fair_queue.hpp>
#include <tunix/scheduling.h>
#include <kernel/wake_source.hpp>

namespace kernel::sched {
class FairPolicy;
class FairHierarchy;
struct FairLane;

enum class FairState : uint8_t { detached, ready, running, delayed, sleeping };
enum class FairStop : uint8_t { ready, blocked, retired };
#if TUNIX_KEY_LATENCY_PROFILE
enum class WakeDecision : uint8_t {
    selected,
    deferred,
    idle,
    protected_dispatch,
    ineligible,
    later_deadline,
    realtime
};
#endif

// An owning lease spans ALL attached states, including neutral sleeping tasks.
// The adapter retains its Thread before admit(). Retire returns that lease for
// release; extract transfers it to the caller across migration/revalidation.
// Object reclamation and thread locks stay outside the policy lock.
class FairTask {
public:
    bool initialize(uint64_t identity, uint32_t weight, uint64_t request_ns);

    FairState state() const {
        return state_ == FairState::delayed && !account_.attached() ? FairState::sleeping : state_;
    }

    const FairPolicy* owner() const {
        return owner_;
    }

    uint64_t identity() const {
        return node_.identity;
    }

#if TUNIX_KEY_LATENCY_PROFILE
    uint64_t wake_decision_ns = 0;
    WakeDecision wake_decision = WakeDecision::deferred;
#endif

    tunix_latency_hint latency_hint() const {
        return latency_;
    }

    void latency_hint(tunix_latency_hint hint) {
        latency_ = hint;
    }

    bool detached_weight(uint32_t weight);

    const FairEntity& account() const {
        return account_;
    }

private:
    friend class FairPolicy;
    friend class FairHierarchy;
    FairLane* lane_ = nullptr;

    struct Node : FairNode {
        FairTask* task;

        explicit Node(FairTask* value) : task(value) {}
    } node_{this};

    FairEntity account_;
    // Runtime since the last actual block, carried across preemption and migration.
    uint32_t burst_ns_ = 0;
    uint32_t blocked_burst_ns_ = 0;
    uint64_t blocked_at_ = 0;
    bool short_burst_ = false;
    tunix_latency_hint latency_ = TU_LATENCY_AUTO;
    FairPolicy* owner_ = nullptr;
    FairState state_ = FairState::detached;
};

struct FairDecision {
    FairTask* candidate = nullptr;
    bool preempt = false;
    uint64_t after_ns = UINT64_MAX; // No fairness event, or relative to observed now.
};

// CPU-local ownership/selection core; the runtime adapter owns clocks and locks.
// Serialize ALL operations under the owning run-queue lock, with IRQs masked.
// Supply a monotonic queue clock; every membership event first accounts current
// execution. A failed operation may still advance that clock/charge execution.
// begin() claims a ready task; stop() MUST only run after leaving its active stack.
// Caller guarantees unique generation identities for tasks in this policy.
class FairPolicy {
public:
    static constexpr uint32_t short_burst_ns = 1000000;
    static constexpr uint64_t expedited_dispatch_ns = 50000;
    static constexpr uint64_t expedited_interval_ns = 1000000;

    /// Optional lock-free tuning read at expiry. The callback must return a valid request length.
    explicit constexpr FairPolicy(uint64_t (*renewal_length)(bool short_burst,
                                                             tunix_latency_hint) = nullptr)
        : renewal_length_(renewal_length) {}

    bool admit(FairTask& task, uint64_t now, int64_t lag = 0);
    bool wake(FairTask& task, uint64_t now);
    /// Called after enqueue. Only a kernel-admitted wait supplies an expiry.
    bool expedite(FairTask& task, WakeTicket ticket);
#if TUNIX_KEY_LATENCY_PROFILE
    void trace_wake(FairTask& task);
    void trace_realtime(uint64_t now);
#endif
    // Select by virtual deadline unless an eligible waiter has an active
    // wakeup preference. Dispatch protection can defer ordinary preemption while
    // CPU service continues to charge the same ledger.
    bool begin(uint64_t now, FairTask*& task, uint64_t protection_ns = 0);
    bool stop(uint64_t now, FairStop disposition);
    /// End fair accounting for a class change on the same active stack.
    bool detach_current(FairTask& task, uint64_t now, int64_t& lag);
    bool retire(FairTask& task, uint64_t now);                // Off-CPU tasks only.
    bool extract(FairTask& task, uint64_t now, int64_t& lag); // Off-CPU migration/class changes.
    bool reweight(FairTask& task, uint64_t now, uint32_t weight);
    bool set_latency(FairTask& task, uint64_t now, tunix_latency_hint hint);
    bool request_length(FairTask& task, uint64_t now, uint64_t request_ns);
    bool observe(uint64_t now, FairDecision& decision);
    bool rebase();
    bool lag(const FairTask& task, int64_t& value) const;

    FairTask* current() const {
        return current_;
    }

    size_t owned() const {
        return owned_;
    }

    size_t ready() const {
        return ready_.count();
    }

    size_t delayed() const {
        return account_.delayed();
    }

    size_t accounted() const {
        return account_.count();
    }

    int64_t virtual_time() const {
        return account_.virtual_time();
    }

private:
    friend class FairHierarchy;
    friend struct FairLane;
    /// Withdraw a runnable proxy whose subtree lost its last runnable member.
    bool block_ready(FairTask&, uint64_t now);
    void block(FairTask&);
    FairLane* lane_ = nullptr;
    FairHierarchy* hierarchy_ = nullptr;

    static FairTask* task(FairNode* node);
    static void sync(FairTask& task);
    bool advance(uint64_t now);
    bool attach(FairTask& task, int64_t lag);
    void prune();
    void normalize(FairTask& task);
    void unlink(FairTask& task);
    void unindex(FairTask& task);
    void index(FairTask& task);

#if TUNIX_KEY_LATENCY_PROFILE
    void trace_decision(uint64_t now, WakeDecision reason);
#endif
    uint64_t (*renewal_length_)(bool short_burst, tunix_latency_hint);
    FairAccount account_;
    FairQueue ready_;
    FairTask* expedited(uint64_t now);
    FairTask* current_ = nullptr;
    FairTask* expedited_ = nullptr;
#if TUNIX_KEY_LATENCY_PROFILE
    FairTask* traced_wake_ = nullptr;
#endif
    WakeTicket expedite_ticket_;
    uint64_t next_expedite_ = 0;
    size_t owned_ = 0;
    uint64_t observed_ = 0, protection_left_ = 0;
    bool clock_started_ = false;
};
}
