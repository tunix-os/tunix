// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace network::nic {
/// Per-lane policy. The owner applies the target to its separately accounted
/// banks; a target alone does not reserve memory or transfer packet ownership.
template <unsigned Initial> class CreditTarget {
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

protected:
    void retain(uint64_t now) {
        decay_at_ = now + quiet_ns;
    }

    void grow(unsigned funded) {
        if (slots_ <= funded && slots_ < capacity_)
            slots_ *= 2; // Automatic targets and the negotiated capacity are powers of two.
    }

    bool automatic() const {
        return automatic_;
    }

private:
    unsigned capacity_, floor_, slots_;
    bool automatic_ = true;
    uint64_t decay_at_{};
};

/** Budget enough posted buffers for a short burst between owner turns. Count
 * validated frames across turns so prompt CQ draining does not conceal a rise
 * in wire rate. Each queue tracks its own demand without another clock read. */
class ReceiveTarget : public CreditTarget<8> {
public:
    using CreditTarget::CreditTarget;
    static constexpr uint64_t burst_ns = 3000000;

    void configure(unsigned requested) {
        if (requested || !automatic())
            frames_ = 0;
        CreditTarget::configure(requested);
    }

    void observe(uint64_t now, unsigned frames, unsigned funded) {
        if (!automatic() || !frames)
            return;
        if (!frames_ || now - start_ >= burst_ns) {
            start_ = now;
            frames_ = 0;
        }
        // Once demand fills this target, counting can resume after it grows.
        if (frames_ < slots())
            frames_ += frames;
        if (frames_ >= (slots() + 3) / 4)
            retain(now);
        if (frames_ >= (slots() + 1) / 2)
            grow(funded);
    }

private:
    unsigned frames_{};
    uint64_t start_{};
};

class TransmitTarget : public CreditTarget<4> {
public:
    using CreditTarget::CreditTarget;

    void observe(uint64_t now, uint64_t backlog, unsigned funded, bool pressure) {
        if (automatic() && pressure && backlog >= slots()) {
            retain(now);
            grow(funded);
        }
    }
};
}
