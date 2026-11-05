#pragma once
#include <stdint.h>

namespace network::socket {
/** Service-wide offer identity allocator shared by all owners. Exhaustion never
 * wraps; request+endpoint checks remain mandatory even with unique tokens. */
class Tokens {
    uint64_t next_;
    uint64_t endpoint_ = 1;

public:
    explicit Tokens(uint64_t initial = 1) : next_(initial) {}

    /** Endpoint IDs share one namespace across protocols and retain owner parity.
     * An accepted child therefore stays on its listener owner after FD creation. */
    uint64_t endpoint(unsigned owner) {
        auto value = __atomic_load_n(&endpoint_, __ATOMIC_RELAXED);
        while (value && value <= (UINT64_MAX >> 1))
            if (__atomic_compare_exchange_n(&endpoint_, &value, value + 1, false, __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED))
                return (value << 1) | (owner & 1);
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
