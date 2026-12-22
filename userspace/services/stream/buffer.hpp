// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/stream_service.h>

namespace service::stream {
/// A single-worker bounded byte stream. Delivery is two-phase: until ACK, the
/// leased prefix cannot be handed to another reader. An abandoned exposed prefix
/// is consumed; cancellation preserves it only after the owner confirms failure.
class Buffer {
public:
    static constexpr unsigned transfer = TU_STREAM_TRANSFER;

    struct Delivery {
        uint64_t token = 0;
        unsigned size = 0;
        uint8_t data[transfer]{};
    };

private:
    unsigned limit_;
    unsigned capacity_ = 0, head_ = 0, used_ = 0, leased_ = 0;
    uint8_t* bytes_ = nullptr;
    uint64_t owner_ = 0, token_ = 0, next_ = 1, deadline_ = 0;

    void copy_prefix(uint8_t* output, unsigned size) const {
        if (!size)
            return;
        const unsigned contiguous = capacity_ - head_;
        const unsigned first = size < contiguous ? size : contiguous;
        memcpy(output, bytes_ + head_, first);
        if (size > first)
            memcpy(output + first, bytes_, size - first);
    }

    bool reserve(unsigned size) {
        if (size <= capacity_)
            return true;
        auto capacity = capacity_ ? uint64_t(capacity_) * 2 : 4096;
        if (capacity < size)
            capacity = size;
        if (capacity > limit_)
            capacity = limit_;
        auto* backing = static_cast<uint8_t*>(malloc(size_t(capacity)));
        if (!backing)
            return false;
        copy_prefix(backing, used_);
        free(bytes_);
        bytes_ = backing;
        capacity_ = capacity;
        head_ = 0;
        return true;
    }

    void finish(bool consume) {
        if (consume) {
            head_ = (uint64_t(head_) + leased_) % capacity_;
            used_ -= leased_;
        }
        owner_ = token_ = deadline_ = 0;
        leased_ = 0;
    }

public:
    explicit Buffer(unsigned limit = TU_STREAM_DEFAULT_BYTES) : limit_(limit) {}

    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    ~Buffer() {
        free(bytes_);
    }

    bool readable() const {
        return used_ && !owner_ && next_;
    }

    bool writable() const {
        return used_ < limit_;
    }

    long write(const uint8_t* bytes, unsigned size) {
        if (size > transfer)
            return 0;
        if (size > limit_ - used_)
            size = limit_ - used_;
        if (!size)
            return 0;
        if (!reserve(used_ + size))
            return -ENOMEM;
        const unsigned tail = (uint64_t(head_) + used_) % capacity_;
        const unsigned contiguous = capacity_ - tail;
        const unsigned first = size < contiguous ? size : contiguous;
        memcpy(bytes_ + tail, bytes, first);
        if (size > first)
            memcpy(bytes_, bytes + first, size - first);
        used_ += size;
        return size;
    }

    /// Lease up to size bytes at time now (nanoseconds). The prefix remains
    /// charged against buffer capacity until acknowledged or retired.
    bool begin(uint64_t owner, unsigned size, uint64_t now, Delivery& out) {
        if (!owner || !size || size > transfer || !readable())
            return false;
        owner_ = owner;
        token_ = next_++; // Zero permanently refuses new leases after wrap.
        leased_ = size < used_ ? size : used_;
        deadline_ = now > UINT64_MAX - 5000000000ull ? UINT64_MAX : now + 5000000000ull;
        out.token = token_;
        out.size = leased_;
        copy_prefix(out.data, leased_);
        return true;
    }

    /// Only the owner of this delivery may confirm consumption or cancel it.
    /// A late acknowledgement cannot consume a newer reader's data.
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

    /// Consume expired deliveries. An absent reader may already have copied
    /// the data, so reissuing it could duplicate bytes in the stream.
    bool expire(uint64_t now) {
        if (!owner_ || now < deadline_)
            return false;
        finish(true);
        return true;
    }
};
}
