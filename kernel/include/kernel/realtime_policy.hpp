// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::sched {
class RealtimeQueue;

enum class RealtimePolicy : uint8_t { fifo, round_robin };

/**
 * Intrusive state for one runnable realtime entity. The scheduler owns the
 * entity and serializes access under its run queue lock. Configure or migrate
 * a queued entity only after removing it from its existing queue.
 */
class RealtimeEntity {
public:
    RealtimeEntity() = default;
    RealtimeEntity(const RealtimeEntity&) = delete;
    RealtimeEntity& operator=(const RealtimeEntity&) = delete;

    /// Priority zero is reserved for the ordinary scheduling class.
    static constexpr unsigned min_priority = 1, max_priority = 99;

    bool configure(RealtimePolicy policy, unsigned priority);
    /// Switch a detached entity back to ordinary scheduling.
    bool deactivate();

    RealtimePolicy policy() const {
        return policy_;
    }

    unsigned priority() const {
        return priority_;
    }

    bool queued() const {
        return owner_ != nullptr;
    }

    /**
     * Charge actual execution only. Preserve unused quantum across a pause
     * or migration. Returns true once this quantum has elapsed.
     */
    bool charge(uint64_t elapsed, uint64_t quantum);
    /// Time until a same-priority peer may displace this entity.
    uint64_t rotation_after(uint64_t quantum) const;

    void renew() {
        consumed_ = 0;
    }

private:
    friend class RealtimeQueue;
    RealtimeQueue* owner_ = nullptr;
    RealtimeEntity *previous_ = nullptr, *next_ = nullptr;
    unsigned priority_ = 0;
    RealtimePolicy policy_ = RealtimePolicy::fifo;
    uint64_t consumed_ = 0;
};

enum class RealtimeEnqueue { tail, resume };
enum class RealtimeChange { policy_and_priority, priority_only, effective };

/**
 * CPU-local FIFO lists indexed by realtime priority. Their fixed geometry
 * comes from the priority range. Runnable entities provide their own links.
 */
class RealtimeQueue {
public:
    RealtimeQueue() = default;
    RealtimeQueue(const RealtimeQueue&) = delete;
    RealtimeQueue& operator=(const RealtimeQueue&) = delete;

    /// Resume puts a preempted entity ahead of equal-priority entries.
    bool insert(RealtimeEntity&, RealtimeEnqueue = RealtimeEnqueue::tail);
    bool remove(RealtimeEntity&);
    /// Apply POSIX list placement to a ready task without allocating.
    bool change(RealtimeEntity&, RealtimePolicy, unsigned priority, RealtimeChange);

    bool empty() const {
        return !(low_ | high_);
    }

    unsigned highest() const;
    RealtimeEntity* first() const;
    RealtimeEntity* take();

private:
    struct Band {
        RealtimeEntity *head = nullptr, *tail = nullptr;
    } bands_[RealtimeEntity::max_priority + 1];

    uint64_t low_ = 0, high_ = 0;

    uint64_t& bitmap(unsigned priority) {
        return priority < 64 ? low_ : high_;
    }
};

/** A running ordinary thread is represented by a null realtime entity.
 * after_ns is UINT64_MAX for tickless execution when no equal peer needs
 * rotation. Callers separately handle affinity, migration and kernel work.
 */
struct RealtimeDecision {
    bool preempt = false;
    uint64_t after_ns = UINT64_MAX;
};

RealtimeDecision realtime_decision(const RealtimeQueue&, const RealtimeEntity* current,
                                   uint64_t quantum);

/**
 * Per-CPU realtime runtime accounting. Work consumes budget even when no
 * ordinary task is ready. Callers may still run realtime work on spare CPU
 * capacity once the budget is spent. All times use the same queue clock.
 */
class RealtimeBudget {
public:
    static constexpr uint64_t period_ns = 100000000, runtime_ns = 95000000;

    void refresh(uint64_t now);
    void charge(uint64_t start, uint64_t now);

    bool exhausted() const {
        return used_ == runtime_ns;
    }

    uint64_t replenish_after(uint64_t now) const {
        return period_ns - (now - window_);
    }

    /// Relative deadline if this realtime task keeps running with ordinary work ready.
    uint64_t exhaust_after(uint64_t now) const;

private:
    uint64_t window_ = 0;
    uint64_t used_ = 0;
};
}
