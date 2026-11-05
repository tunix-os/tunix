#pragma once
#include "identification.hpp"
#include <stddef.h>

namespace network::internet {
/** Owner-local source-address history, independent of interface/Owner objects.
 * One logical worker owns this table for its entire provider lifetime. All
 * protocol objects borrowing a record must retire before the table is destroyed.
 * No allocation or eviction occurs on the packet path. A full table refuses
 * admission rather than forgetting possibly outstanding fragment identities.
 */
template <size_t Capacity> class IdHistory {
    static_assert(Capacity);

    struct Record {
        uint64_t domain{};
        uint32_t source{};
        DatagramIds ids;
    } records_[Capacity]{};

    unsigned owner_{}, owners_{};
    uint64_t recovery_fence_{};
    bool initialized_{}, fenced_{};

public:
    IdHistory() = default;
    IdHistory(const IdHistory&) = delete;
    IdHistory& operator=(const IdHistory&) = delete;

    /** Startup only. Layout cannot change after any address has been admitted. */
    bool initialize(unsigned owner, unsigned owners) {
        if (initialized_ || !owners || owners > 16 || (owners & (owners - 1)) || owner >= owners)
            return false;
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
            return DatagramIds::lifetime;
        const auto elapsed = now - recovery_fence_;
        return elapsed < DatagramIds::lifetime ? DatagramIds::lifetime - elapsed : 0;
    }

    /** Stable borrowed record. Removing an address does not remove this entry;
     * re-addition or moving it to another interface resumes its old allocation.
     * The conservative bound retains tombstones until provider destruction.
     */
    DatagramIds* admit(uint64_t domain, uint32_t source) {
        if (!initialized_ || !domain || !source)
            return nullptr;
        Record* free = nullptr;
        for (auto& record : records_) {
            if (record.domain == domain && record.source == source)
                return &record.ids;
            if (!record.domain && !free)
                free = &record;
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
        if (quiet_remaining(now))
            return false;
        for (auto& record : records_)
            if (record.domain && &record.ids == &ids)
                return ids.acquire(now, result);
        return false;
    }
};
}
