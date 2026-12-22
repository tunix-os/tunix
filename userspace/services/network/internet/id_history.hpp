// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "identification.hpp"
#include "../configuration/buffer.hpp"
#include <stddef.h>

namespace network::internet {
/** Owner-local source-address history, independent of interface/Owner objects.
 * One logical worker owns this table for its entire provider lifetime. All
 * protocol objects borrowing a record must retire before the table is destroyed.
 * Configuration preparation funds stable slots. No allocation or eviction
 * occurs on the packet path or after a configuration becomes visible.
 */
class IdHistory {

    struct Record {
        uint64_t domain{};
        uint32_t source{};
        DatagramIds ids;
    };

    configuration::Buffer<Record*> records_;

    unsigned owner_{}, owners_{};
    uint64_t recovery_fence_{}, recovery_delay_ = DatagramIds::lifetime;
    bool initialized_{}, fenced_{};

public:
    IdHistory() = default;

    ~IdHistory() {
        for (auto* record : records_)
            free(record);
    }

    IdHistory(const IdHistory&) = delete;
    IdHistory& operator=(const IdHistory&) = delete;

    /** Startup only. Layout cannot change after admission. Production uses the
     * full lifetime; zero delay is reserved for isolated, drained-peer fixtures.
     * Even those fixtures must supply the TX retirement fence. */
    bool initialize(unsigned owner, unsigned owners, uint64_t delay = DatagramIds::lifetime) {
        if (initialized_ || !owners || owners > DatagramIds::value_count ||
            (owners & (owners - 1)) || owner >= owners)
            return false;
        recovery_delay_ = delay;
        owner_ = owner;
        owners_ = owners;
        initialized_ = true;
        return true;
    }

    /** Trusted lifecycle caller supplies the completed old-egress fence, never
     * crash detection time. One-shot: repeated observations cannot shorten or
     * restart the recovery interval. Uncertain retirement must not call this.
     */
    bool recovery_fenced(uint64_t now) {
        if (!initialized_ || fenced_)
            return false;
        recovery_fence_ = now;
        fenced_ = true;
        return true;
    }

    uint64_t quiet_remaining(uint64_t now) const {
        if (!fenced_ || now < recovery_fence_)
            return recovery_delay_;
        const auto elapsed = now - recovery_fence_;
        return elapsed < recovery_delay_ ? recovery_delay_ - elapsed : 0;
    }

    DatagramIds* find(uint64_t domain, uint32_t source) {
        for (auto* record : records_)
            if (record->domain == domain && record->source == source)
                return &record->ids;
        return nullptr;
    }

    size_t available() const {
        size_t result = 0;
        for (const auto* record : records_)
            result += !record->domain;
        return result;
    }

    /** Called before commit with the owner stopped. Every successful allocation
     * is useful backing even if another preflight check rejects the edit. */
    bool reserve_available(size_t required) {
        for (auto spare = available(); spare < required; ++spare) {
            auto* memory = malloc(sizeof(Record));
            if (!memory)
                return false;
            auto* record = new (memory) Record{};
            if (!records_.append(record)) {
                free(record);
                return false;
            }
        }
        return true;
    }

    /** Paused configuration boundary. Keep all published sources and any
     * withdrawn source whose last proved TX fence is still within the lifetime. */
    template <class Published> void reclaim(uint64_t now, Published published) {
        for (auto* record : records_)
            if (record->domain && !published(record->domain, record->source) &&
                record->ids.forgettable(now))
                *record = {};
    }

    /// Avoid a clock syscall when every allocated ID already has a TX fence.
    bool needs_quiescence() const {
        for (const auto* record : records_)
            if (record->domain && record->ids.needs_quiescence())
                return true;
        return false;
    }

    /** One worker has fenced ALL attached egress, not only a single NIC. */
    void quiescent(uint64_t now) {
        for (auto* record : records_)
            if (record->domain)
                record->ids.quiescent(now);
    }

    /** Pending non-atomic output must arm this deadline, even when there are no
     * ARP/TCP timers or new incoming packets to wake its worker. */
    uint64_t retry_deadline(uint64_t domain, uint32_t source, uint64_t now) {
        if (!fenced_)
            return UINT64_MAX;
        if (quiet_remaining(now))
            return recovery_fence_ <= UINT64_MAX - recovery_delay_
                       ? recovery_fence_ + recovery_delay_
                       : UINT64_MAX;
        auto* ids = find(domain, source);
        return ids ? ids->retry_deadline() : UINT64_MAX;
    }

    /** Stable borrowed record. Removing an address does not remove this entry;
     * re-addition or moving it to another interface resumes its old allocation.
     * A withdrawn record can be reclaimed only after its last TX fence ages.
     */
    DatagramIds* admit(uint64_t domain, uint32_t source) {
        if (!initialized_ || !domain || !source)
            return nullptr;
        Record* free = nullptr;
        for (auto* record : records_) {
            if (record->domain == domain && record->source == source)
                return &record->ids;
            if (!record->domain && !free)
                free = record;
        }
        if (!free || !free->ids.partition(owner_, owners_))
            return nullptr;
        free->domain = domain;
        free->source = source;
        return &free->ids;
    }

    /** Non-atomic datagrams only. Atomic DF traffic does not call this allocator.
     * Ordinary per-record wrap still needs DatagramIds::quiescent after TX has
     * retired; the startup fence cannot waive that later lifetime requirement.
     */
    bool acquire(DatagramIds& ids, uint64_t now, uint16_t& result) {
        if (!fenced_ || quiet_remaining(now))
            return false;
        for (auto* record : records_)
            if (record->domain && &record->ids == &ids)
                return ids.acquire(now, result);
        return false;
    }
};
}
