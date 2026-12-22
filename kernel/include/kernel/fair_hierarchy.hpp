// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/fair_policy.hpp>
#include <kernel/object_index.hpp>
#include <kernel/workload_path.hpp>

namespace kernel::sched {

class FairHierarchy;

/// A CPU-local ledger for one workload. Backing comes from admitted threads.
struct FairLane {
    explicit constexpr FairLane(uint64_t (*renew)(bool, tunix_latency_hint) = nullptr)
        : queue(renew) {
        queue.lane_ = this;
    }

    ObjectNode index; ///< CPU-local lookup by immutable workload identity.
    FairTask proxy;   ///< The workload's scheduling entity in the parent queue.
    FairPolicy queue; ///< Direct threads and child workload entities.
    FairPolicy* parent = nullptr;
    FairLane* spare = nullptr; ///< Pool linkage while no queue owns this record.
};

/// A run-queue lock covers the entire hierarchy. The pool callbacks only move
/// preallocated records. Selecting a task touches one queue per ancestor.
class FairHierarchy {
public:
    using Renewal = uint64_t (*)(bool, tunix_latency_hint);

    struct Pool {
        FairLane* (*acquire)();
        void (*release)(FairLane*);
    };

    constexpr FairHierarchy(Renewal renewal, const Pool& pool)
        : root_(renewal), renewal_(renewal), pool_(pool) {
        root_.hierarchy_ = this;
    }

    bool admit(FairTask&, uint64_t now, int64_t lag, const WorkloadPath&);
    bool relocate(FairTask&, uint64_t now, const WorkloadPath&);
    bool wake(FairTask&, uint64_t now);
    bool begin(uint64_t now, FairTask*&, uint64_t protection_ns);
    bool stop(uint64_t now, FairStop);
    bool detach_current(FairTask&, uint64_t now, int64_t& lag);
    bool extract(FairTask&, uint64_t now, int64_t& lag);
    bool reweight(FairTask&, uint64_t now, uint32_t weight);
    bool set_latency(FairTask&, uint64_t now, tunix_latency_hint);
    bool observe(uint64_t now, FairDecision&);
    bool expedite(FairTask&, WakeTicket);
#if TUNIX_KEY_LATENCY_PROFILE
    void trace_wake(FairTask&);
    void trace_realtime(uint64_t now);
#endif
    FairTask* current() const {
        return current_;
    }

    size_t ready() const {
        return ready_;
    }

    bool owns(const FairTask& task) const {
        return task.owner_ && task.owner_->hierarchy_ == this;
    }

    bool matches(const FairTask&, const WorkloadPath&) const;

private:
    FairPolicy* lane(const WorkloadPath&, uint64_t now);
    bool advance(uint64_t now);
    void reconcile(FairPolicy*, uint64_t now);
    void clear_preference(FairTask&);

    static FairPolicy* child(FairTask* task) {
        return task && task->lane_ ? &task->lane_->queue : nullptr;
    }

    FairPolicy root_;
    ObjectIndex lanes_;
    Renewal renewal_;
    const Pool& pool_;
    FairTask* current_ = nullptr;
    FairTask* preferred_ = nullptr;
#if TUNIX_KEY_LATENCY_PROFILE
    FairTask* traced_ = nullptr;
#endif
    uint64_t preferred_until_ = 0, next_preference_ = 0, now_ = 0;
    size_t ready_ = 0;
};

}
