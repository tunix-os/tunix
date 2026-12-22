// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <kernel/fair_ledger.hpp>

namespace kernel::sched {
class FairAccount;

/// Accounting membership is independent of runnable/tree membership. The
/// scheduler owner must retain delayed sleepers until remove() succeeds.
class FairEntity {
public:
    FairEntity() = default;
    FairEntity(const FairEntity&) = delete;
    FairEntity& operator=(const FairEntity&) = delete;

    bool initialize(uint32_t weight, uint64_t request_ns);

    bool attached() const {
        return owner_ && FairLedger::active(node_);
    }

    bool resident() const {
        return owner_ != nullptr;
    }

    int64_t runtime() const;
    int64_t deadline() const;

    uint32_t weight() const {
        return weight_;
    }

    uint32_t remainder() const {
        return remainder_;
    }

    uint64_t remaining() const {
        return remaining_;
    }

    uint64_t request() const {
        return request_;
    }

private:
    friend class FairAccount;
    FairAccount* owner_ = nullptr;
    FairLedgerNode node_;
    uint64_t request_ = 0, remaining_ = 0;
    uint32_t weight_ = 0, remainder_ = 0;
};

/// Pure bounded integer ledger, not dispatch policy. Caller owns synchronization,
/// current/ready/delayed state and references, and must drain before destruction.
/// No allocation, clock reads, locks or implicit saturation. Failed mutations
/// leave state unchanged. Keep the queue index synchronized with changed keys.
class FairAccount {
public:
    static constexpr uint64_t scale = 1ull << 16;          // Virtual ticks per ns / weight.
    static constexpr uint32_t maximum_weight = 1024 * 100; // 100x normal at app scope.
    static constexpr size_t maximum_members = 1ull << 20;
    static constexpr uint64_t maximum_request = 1000000000;
    static constexpr int64_t coordinate_limit = 1ll << 60;

    FairAccount() = default;
    FairAccount(const FairAccount&) = delete;
    FairAccount& operator=(const FairAccount&) = delete;

    /// Lag is physical service in scale/ns units. Empty destinations normalize
    /// lag to zero, preserving request and carried service. Populated placement
    /// rounds runtime upward, never granting more than the imported credit.
    bool attach(FairEntity& entity, int64_t lag = 0);
    bool remove(FairEntity& entity);
    bool lag(const FairEntity& entity, int64_t& out) const;
    bool charge(FairEntity& entity, uint64_t elapsed_ns);
    bool reweight(FairEntity& entity, uint32_t weight);
    bool request_length(FairEntity& entity, uint64_t request_ns);

    int64_t virtual_time() const;
    bool eligible(const FairEntity& entity) const;
    /// Round an ineligible competitor's crossing conservatively to whole ns,
    /// including at most one extra ns for the running entity's remainder.
    /// Returns zero if already eligible; combine with request/external events.
    /// The target must stay stationary while a different member executes.
    bool eligibility_after(const FairEntity& entity, uint64_t& ns) const;
    /// Same crossing calculation for an index's minimum stationary runtime.
    bool eligibility_after_runtime(int64_t runtime, uint64_t& ns) const;

    /// Constant-time epoch translation, preserving ordering and relative lag.
    /// Translate the runnable index epoch in the same critical section.
    /// A failed rebase reports no offset and changes nothing.
    bool rebase(int64_t& offset);

    size_t count() const {
        return ledger_.total().count;
    }

    uint64_t weight() const {
        return ledger_.total().weight;
    }

    bool delay(FairEntity& entity);
    bool undelay(FairEntity& entity);

    void prune() {
        ledger_.prune();
    }

    size_t delayed() const {
        return ledger_.delayed().count;
    }

    bool first_delayed(int64_t& runtime) const;

private:
    friend class FairEntity;
    FairLedger ledger_;
    __int128 origin_ = 0;
    size_t residents_ = 0;

    __int128 sum() const {
        const auto total = ledger_.total();
        return total.sum - origin_ * total.weight;
    }
};
}
