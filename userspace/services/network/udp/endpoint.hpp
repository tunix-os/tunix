#pragma once
#include "wire.hpp"
#include "../packet_pool.hpp"
#include <errno.h>

namespace network::udp {
/** A borrowed receive view remains valid only until ACK/cancel/release. The
 * broker copies it into private staging before userspace copyout. Tokens come
 * from the session's nonrecycled offer ledger, not a client-chosen value. */
template <class Address = uint32_t> struct BasicOffer {
    uint64_t token{};
    Address address{};
    uint16_t port{};
    internet::Bytes bytes{};
    size_t original{}, result{};
    bool truncated{};
};

/** Owner-confined UDP receive queue. Pins use the existing N1 packet pool;
 * remote final releases defer recycling to the allocating owner. Socket buffers
 * bound both bytes and records, including zero-byte messages. An outstanding
 * offer reserves the head; failed copies cancel without consuming it. */
using Offer = BasicOffer<>;

template <class Pool, unsigned Records = 16, class Address = uint32_t> class Endpoint {
    using Offer = BasicOffer<Address>;
    static_assert(Records);

    struct Message {
        typename Pool::Pin pin;
        Address address{};
        uint16_t port{};
    } queue_[Records];

    unsigned head_{}, count_{};
    size_t bytes_{}, limit_{};
    uint64_t token_{};
    bool peek_{}, read_closed_{}, write_closed_{};

    void consume() {
        auto& message = queue_[head_];
        bytes_ -= message.pin.size();
        message.pin.reset();
        head_ = (head_ + 1) % Records;
        --count_;
    }

    void discard_unoffered() {
        if (token_)
            return;
        while (count_)
            consume();
    }

public:
    explicit Endpoint(size_t limit = 65536) : limit_(limit) {}

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    ~Endpoint() {
        close();
    }

    /** Failure retains caller ownership. No allocation or synchronization. */
    bool receive(typename Pool::Pin& pin, Address address, uint16_t port) {
        if (!pin || read_closed_ || count_ == Records || pin.size() > limit_ - bytes_)
            return false;
        auto& message = queue_[(head_ + count_) % Records];
        message.address = address;
        message.port = port;
        bytes_ += pin.size();
        message.pin = static_cast<typename Pool::Pin&&>(pin);
        ++count_;
        return true;
    }

    int offer(uint64_t token, size_t capacity, bool peek, bool full_length, Offer& result) {
        if (!token)
            return EINVAL;
        if (token_)
            return EAGAIN;
        if (!count_) {
            if (read_closed_) {
                result = {};
                return 0;
            }
            return EAGAIN;
        }
        const auto& message = queue_[head_];
        const auto original = message.pin.size();
        const auto copied = original < capacity ? original : capacity;
        token_ = token;
        peek_ = peek;
        result = {token,
                  message.address,
                  message.port,
                  {message.pin.data(), copied},
                  original,
                  full_length ? original : copied,
                  copied < original};
        return 0;
    }

    /** Idempotent ACK tracking belongs to the broker session ledger. A stale
     * token here never consumes a later datagram, including a zero-byte one. */
    bool finish(uint64_t token, bool copied) {
        if (!token || token != token_)
            return false;
        if (copied && !peek_)
            consume();
        token_ = 0;
        if (read_closed_)
            discard_unoffered();
        return true;
    }

    int resize(size_t bytes) {
        if (bytes < bytes_)
            return EBUSY;
        if (!bytes || bytes > 1024 * 1024)
            return EINVAL;
        limit_ = bytes;
        return 0;
    }

    void shutdown(unsigned how) {
        if (how != 1) {
            read_closed_ = true;
            discard_unoffered();
        }
        if (how != 0)
            write_closed_ = true;
    }

    void close() {
        token_ = 0;
        read_closed_ = write_closed_ = true;
        discard_unoffered();
    }

    bool readable() const {
        return read_closed_ || (count_ && !token_);
    }

    bool writable() const {
        return !write_closed_;
    }

    bool offered() const {
        return token_ != 0;
    }

    unsigned records() const {
        return count_;
    }

    size_t bytes() const {
        return bytes_;
    }
};
}
