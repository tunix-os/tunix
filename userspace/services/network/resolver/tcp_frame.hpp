#pragma once
#include "wire.hpp"

namespace network::resolver {
/** Owner-local DNS-over-TCP framing, with caller-owned bounded message storage.
 * Feed may consume only a prefix of input: coalesced next frames stay with the
 * transport. A completed frame remains pinned until release(), so parsing never
 * races reuse. Capacity/protocol failure is terminal; reconnect or destroy the
 * reader instead of interpreting the unconsumed stream as a new length prefix.
 */
class TcpFrame {
public:
    enum class State { incomplete, complete, capacity, malformed };

private:
    uint8_t* storage_;
    size_t capacity_;
    uint8_t prefix_[2]{};
    unsigned prefix_bytes_{};
    size_t bytes_{}, length_{};
    State state_ = State::incomplete;

public:
    TcpFrame(uint8_t* storage, size_t capacity) : storage_(storage), capacity_(capacity) {
        if (!storage || capacity < 12)
            state_ = State::capacity;
    }

    TcpFrame(const TcpFrame&) = delete;
    TcpFrame& operator=(const TcpFrame&) = delete;

    State state() const {
        return state_;
    }

    View message() const {
        return state_ == State::complete ? View{storage_, length_} : View{};
    }

    /// True when EOF truncates an incomplete frame; complete/error states stand alone.
    bool partial() const {
        return state_ == State::incomplete && prefix_bytes_ != 0;
    }

    /// Input packet backing must not overlap the caller-provided scratch storage.
    State feed(View input, size_t& consumed) {
        consumed = 0;
        if (state_ != State::incomplete)
            return state_;
        if (!input.data && input.size)
            return state_ = State::malformed;
        while (prefix_bytes_ < 2 && consumed < input.size)
            prefix_[prefix_bytes_++] = input.data[consumed++];
        if (prefix_bytes_ != 2)
            return state_;
        if (!length_) {
            length_ = read16(prefix_);
            if (length_ < 12)
                return state_ = State::malformed;
            if (length_ > capacity_)
                return state_ = State::capacity;
        }
        const size_t available = input.size - consumed;
        const size_t remaining = length_ - bytes_;
        const auto count = available < remaining ? available : remaining;
        if (count)
            memcpy(storage_ + bytes_, input.data + consumed, count);
        bytes_ += count;
        consumed += count;
        if (bytes_ == length_)
            state_ = State::complete;
        return state_;
    }

    /** Caller has finished parsing and released all borrowed response views. */
    bool release() {
        if (state_ != State::complete)
            return false;
        prefix_bytes_ = 0;
        bytes_ = length_ = 0;
        state_ = State::incomplete;
        return true;
    }
};
}
