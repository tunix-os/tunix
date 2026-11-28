#pragma once
#include <stdint.h>

namespace network::nic {
/// Per-lane policy. The owner applies the target to its separately accounted
/// banks; a target alone does not reserve memory or transfer packet ownership.
template<unsigned Initial> class CreditTarget {
public:
    static constexpr unsigned initial = Initial;
    static constexpr uint64_t quiet_ns = 1000000000;

    explicit CreditTarget(unsigned capacity)
        : capacity_(capacity), floor_(capacity < initial ? capacity : initial), slots_(floor_) {}

    void configure(unsigned requested) {
        if (requested)
            slots_ = requested < capacity_ ? requested : capacity_;
        else if (!automatic_)
            slots_ = floor_;
        automatic_ = !requested;
    }

    void observe(uint64_t now, uint64_t backlog, unsigned funded, bool pressure) {
        if (!automatic_ || !pressure || backlog < slots_)
            return;
        decay_at_ = now + quiet_ns;
        if (slots_ <= funded && slots_ < capacity_)
            slots_ *= 2; // Both the initial target and negotiated capacity are powers of two.
    }

    void tick(uint64_t now) {
        if (automatic_ && slots_ > floor_ && now >= decay_at_) {
            slots_ /= 2;
            decay_at_ = now + quiet_ns;
        }
    }

    unsigned slots() const {
        return slots_;
    }

    uint64_t deadline() const {
        return automatic_ && slots_ > floor_ ? decay_at_ : UINT64_MAX;
    }

private:
    unsigned capacity_, floor_, slots_;
    bool automatic_ = true;
    uint64_t decay_at_{};
};

using ReceiveTarget = CreditTarget<8>;
using TransmitTarget = CreditTarget<4>;
}
