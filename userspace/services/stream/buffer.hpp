#pragma once
#include <stdint.h>
#include <stddef.h>

namespace service::stream {
// A single-worker bounded byte stream. Delivery is two-phase: until ACK, the
// leased prefix cannot be handed to another reader. An abandoned exposed prefix
// is consumed; cancellation preserves it only after the owner confirms failure.
class Buffer {
public:
    static constexpr unsigned capacity = 4096, transfer = 256;

    struct Delivery {
        uint64_t token = 0;
        unsigned size = 0;
        uint8_t data[transfer]{};
    };

private:
    uint8_t bytes_[capacity]{};
    unsigned head_ = 0, used_ = 0, leased_ = 0;
    uint64_t owner_ = 0, token_ = 0, next_ = 1, deadline_ = 0;

    void finish(bool consume) {
        if (consume) {
            head_ = (head_ + leased_) % capacity;
            used_ -= leased_;
        }
        owner_ = token_ = deadline_ = 0;
        leased_ = 0;
    }

public:
    bool readable() const {
        return used_ && !owner_ && next_;
    }

    bool writable() const {
        return used_ < capacity;
    }

    unsigned write(const uint8_t* bytes, unsigned size) {
        if (size > transfer)
            return 0;
        if (size > capacity - used_)
            size = capacity - used_;
        for (unsigned i = 0; i < size; ++i)
            bytes_[(head_ + used_ + i) % capacity] = bytes[i];
        used_ += size;
        return size;
    }

    bool begin(uint64_t owner, unsigned size, uint64_t now, Delivery& out) {
        if (!owner || !size || size > transfer || !readable())
            return false;
        owner_ = owner;
        token_ = next_++; // Zero permanently refuses new leases after wrap.
        leased_ = size < used_ ? size : used_;
        deadline_ = now > UINT64_MAX - 5000000000ull ? UINT64_MAX : now + 5000000000ull;
        out.token = token_;
        out.size = leased_;
        for (unsigned i = 0; i < leased_; ++i)
            out.data[i] = bytes_[(head_ + i) % capacity];
        return true;
    }

    bool ack(uint64_t owner, uint64_t token, bool consume) {
        if (!owner || owner != owner_ || !token || token != token_)
            return false;
        finish(consume);
        return true;
    }

    void detach(uint64_t owner) {
        if (owner && owner == owner_)
            finish(true);
    }

    bool expire(uint64_t now) {
        if (!owner_ || now < deadline_)
            return false;
        finish(true);
        return true;
    }
};
}
