#pragma once
#include <stdint.h>

namespace network::internet {
/** Single-owner IDs for fragmentable datagrams. Each ID is used at most once
 * in an epoch. Reuse requires an explicit whole-egress completion fence followed
 * by a two-minute hold-down, not a timeout measured from packet allocation.
 * This conservative first profile bounds non-DF admission; atomic DF traffic is
 * independent. Per-destination ID spaces are a later measured optimization.
 */
class DatagramIds {
    uint32_t issued_{};
    uint64_t drained_at_{};
    bool drained_{};

public:
    static constexpr uint64_t lifetime = 120000000000ull;

    /** Caller proves there are no retained local frames/pending datagrams or
     * outstanding driver TX leases. Repeated idle observations do not reset time. */
    void quiescent(uint64_t now) {
        if (!drained_) {
            drained_ = true;
            drained_at_ = now;
        }
    }

    bool acquire(uint64_t now, uint16_t& result) {
        if (issued_ == 65536) {
            if (!drained_ || now < drained_at_ || now - drained_at_ < lifetime)
                return false;
            issued_ = 0;
        }
        result = uint16_t(issued_++);
        drained_ = false;
        return true;
    }
};
}
