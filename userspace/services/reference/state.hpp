// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "protocol.hpp"

namespace service_reference {

enum class Phase { free, preparing, queued, executing, terminal, delivered, exhausted };
enum class Result { ok, ignored, rejected, protocol_error, wrong_state, closed };

struct Usage {
    uint64_t requests{};  ///< Reserved logical request credits.
    uint64_t bytes{};     ///< Reserved payload capacity in bytes.
    uint64_t responses{}; ///< Reserved response credits, independent of queue readiness.
};

/**
 * Aggregate request/byte/response reservations across connection ledgers.
 * The same private lock must cover this budget and every ledger using it; keep
 * the budget alive until they drain. These are protocol backpressure credits,
 * not allocator/kernel charges or permission to exceed process resource ceilings.
 * @see [Protocol accounting](service-execution.md)
 */
class Budget {
public:
    explicit Budget(Usage limit) : limit_(limit) {}

    Budget(const Budget&) = delete;
    Budget& operator=(const Budget&) = delete;
    Usage usage() const;

private:
    friend class Ledger;
    bool reserve(uint64_t bytes);
    void release(uint64_t bytes);
    Usage limit_;
    Usage used_{};
};

struct Entry {
    Phase phase{Phase::free};
    uint64_t generation{1};
    Record submission{};
    Outcome outcome{Outcome::none};
    uint32_t output_size{};
    uint64_t charge{}; ///< Payload reservation returned only when this entry retires.
    bool acknowledged{};
};

/**
 * Caller owns synchronization and backing storage. No allocations, syscalls,
 * queue pointers or implicit cleanup. Entries are the bounded job/completion
 * ledger: queued entries are claimable, terminal entries are sendable.
 * Copy/validate input outside the lock between prepare and accept. After local
 * cleanup, reject preparation or discard disconnected entries under the lock.
 * finish is called only after the worker's last buffer access. Retire all entries
 * before destroying this object or its Budget; never copy a live ledger.
 *
 * Bounded protocol state and credit accounting for one connection incarnation.
 * Prepare reserves resources; accept publishes admission; claim transfers execution
 * ownership. A terminal result retains credits until delivery/release or explicit
 * disconnect cleanup. Unknown remote effects must never be converted to retry.
 * @see [Subsystem contract](service-execution.md)
 */
class Ledger {
public:
    Ledger(Budget& budget, Identity identity, uint32_t slots, uint32_t slot_bytes);
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;

    Result prepare(const Record& submission);
    Result reject_preparation(Key key);
    Result accept(Key key);
    Result claim(Key key, uint64_t monotonic_now);
    /// Sole executing owner, before any effect/publication: a definitive EAGAIN
    /// may return a claim to the queue. Never use after an ambiguous submission.
    Result requeue_unstarted(Key key);
    Result cancel(Key key);
    Result finish(Key key, Outcome outcome, uint32_t output_size);
    Result acknowledge(Key key);
    Result deliver(Key key);
    Result release(Key key);
    void disconnect();
    Result discard(Key key);

    const Entry* entry(uint32_t slot) const;
    uint64_t high_water() const;
    bool closed() const;

private:
    Result find(Key key, Entry*& entry);
    void retire(Entry& entry, bool advance);
    void terminal(Entry& entry, Outcome outcome, uint32_t output_size);

    Budget& budget_;
    Identity identity_;
    uint32_t slots_;
    uint32_t slot_bytes_;
    uint64_t high_water_{};
    bool closed_{};
    Entry entries_[max_slots]{};
};

}
