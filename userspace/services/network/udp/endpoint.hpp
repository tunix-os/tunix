// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "wire.hpp"
#include "../packet_pool.hpp"
#include <errno.h>
#include <new>
#include <stdlib.h>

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

using Offer = BasicOffer<>;
inline constexpr size_t default_receive_buffer = 212992;

/** Owner-confined FIFO. Socket admission accounts packet backing and queue
 * records, including empty packets. An outstanding offer reserves the first
 * pin; a failed copy can cancel without consuming it. */
template <class Pool, class Address = uint32_t> class Endpoint {
    using Offer = BasicOffer<Address>;
    static constexpr unsigned block_records = 16;

    struct Message {
        typename Pool::Pin pin;
        Address address{};
        uint16_t port{};
    };

    struct Block {
        Block* next{};
        Message records[block_records];
    };

    Block *head_{}, *tail_{};
    unsigned read_{}, write_{};
    size_t count_{}, bytes_{}, charged_{}, limit_{};
    uint64_t token_{};
    bool peek_{}, read_closed_{}, write_closed_{};

    void consume() {
        auto& message = head_->records[read_++];
        bytes_ -= message.pin.size();
        charged_ -= message.pin.allocation_bytes() + sizeof(Message);
        message.pin.reset();
        if (!--count_) {
            read_ = write_ = 0; // Keep one warm block until close.
        } else if (read_ == block_records) {
            auto* drained = head_;
            head_ = drained->next;
            read_ = 0;
            drained->~Block();
            free(drained);
        }
    }

    void discard_unoffered() {
        if (token_)
            return;
        while (count_)
            consume();
    }

public:
    explicit Endpoint(size_t limit = default_receive_buffer) : limit_(limit) {}

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    ~Endpoint() {
        close();
    }

    /** Append only after admission and storage succeed. Failure leaves the pin
     * with the caller. The owner serializes this with offers and retirement. */
    bool receive(typename Pool::Pin& pin, Address address, uint16_t port) {
        const auto charge = pin.allocation_bytes() + sizeof(Message);
        if (!pin || read_closed_ || charged_ > limit_ || charge > limit_ - charged_)
            return false;
        if (!tail_ || write_ == block_records) {
            auto* memory = malloc(sizeof(Block));
            if (!memory)
                return false;
            auto* block = new (memory) Block{};
            (tail_ ? tail_->next : head_) = block;
            tail_ = block;
            write_ = 0;
        }
        auto& message = tail_->records[write_++];
        message.address = address;
        message.port = port;
        bytes_ += pin.size();
        charged_ += charge;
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
        const auto& message = head_->records[read_];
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
        if (!bytes || bytes > INT32_MAX)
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
        if (head_) {
            head_->~Block();
            free(head_);
            head_ = tail_ = nullptr;
        }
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

    size_t records() const {
        return count_;
    }

    size_t bytes() const {
        return bytes_;
    }
};
}
