// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace network::socket {
/** Startup-fixed logical owner layout. CPU migration never changes these IDs.
 * Kernel socket handles treat IDs as opaque; runtime dispatch must use this
 * same layout. Changing the owner count requires a fresh provider incarnation.
 */
class OwnerLayout {
    unsigned count_, bits_ = 0;

public:
    explicit constexpr OwnerLayout(unsigned count = 2) : count_(count) {
        if (!count || count > (1u << 16) || (count & (count - 1))) {
            count_ = 0;
            return;
        }
        while ((1u << bits_) < count)
            ++bits_;
    }

    constexpr unsigned count() const {
        return count_;
    }

    constexpr uint64_t maximum_counter() const {
        return count_ ? UINT64_MAX >> bits_ : 0;
    }

    constexpr uint64_t encode(uint64_t counter, unsigned owner) const {
        return counter && counter <= maximum_counter() && owner < count_
                   ? (counter << bits_) | owner
                   : 0;
    }

    /// UINT32_MAX rejects invalid IDs/layouts rather than assigning owner zero.
    constexpr unsigned owner(uint64_t endpoint) const {
        return count_ && (endpoint >> bits_) ? unsigned(endpoint & (count_ - 1)) : UINT32_MAX;
    }
};

/** Service-wide offer identity allocator shared by all owners. Exhaustion never
 * wraps; request+endpoint checks remain mandatory even with unique tokens. */
class Tokens {
    uint64_t next_;
    uint64_t endpoint_ = 1;
    const OwnerLayout layout_;

public:
    explicit Tokens(uint64_t initial = 1, unsigned owners = 2) : next_(initial), layout_(owners) {}

    unsigned owner(uint64_t endpoint) const {
        return layout_.owner(endpoint);
    }

    /** Endpoint IDs share one namespace across protocols and encode a logical owner.
     * The default two-owner layout preserves existing parity-based IDs. Invalid
     * owner numbers fail before advancing the allocator; they never alias a peer.
     */
    uint64_t endpoint(unsigned owner) {
        if (owner >= layout_.count())
            return 0;
        auto value = __atomic_load_n(&endpoint_, __ATOMIC_RELAXED);
        while (value && value <= layout_.maximum_counter())
            if (__atomic_compare_exchange_n(&endpoint_, &value, value + 1, false, __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED))
                return layout_.encode(value, owner);
        return 0;
    }

    uint64_t take() {
        auto value = __atomic_load_n(&next_, __ATOMIC_RELAXED);
        while (value)
            if (__atomic_compare_exchange_n(&next_, &value, value + 1, false, __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED))
                return value;
        return 0;
    }
};

}
