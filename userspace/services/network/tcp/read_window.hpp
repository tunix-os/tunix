// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/network_receive.hpp>
#include "../profile.hpp"

namespace network::tcp {
/** One owner-confined read-ahead publication. Absolute positions never repeat
 * across withdrawal/restart. TCP remains the authority over queued stream bytes;
 * an application cursor can acknowledge only already published data. */
class ReadWindow {
    receive::Cursor* cursor_{};
    receive::Header* header_{};
    unsigned capacity_{};
    uint64_t identity_{}, base_{}, head_{}, tail_{}, expiry_{};
    bool active_{}, poisoned_{};

    template <class Conn> bool account(uint64_t position, Conn& tcp) {
        if (position < head_ || position > tail_)
            return false;
        const unsigned count = unsigned(position - head_);
        if (count && !tcp.consume(count))
            return false;
        if (profile::active)
            profile::active->values[profile::tcp_window_bytes] += count;
        head_ = position;
        return true;
    }

public:
    bool attach(const receive::Attachment& a) {
        if (cursor_ || a.reserved || !a.identity || !a.data || !a.cursor || a.pages < 2 ||
            a.pages > receive::maximum_pages || (a.pages & (a.pages - 1)))
            return false;
        cursor_ = reinterpret_cast<receive::Cursor*>(a.cursor);
        header_ = reinterpret_cast<receive::Header*>(a.data);
        capacity_ = receive::capacity(a.pages);
        identity_ = a.identity;
        return true;
    }

    uint64_t identity() const {
        return identity_;
    }

    uint64_t deadline() const {
        return expiry_ ? expiry_ : UINT64_MAX;
    }

    /// Stop new claims before servicing a competing operation. A busy copy
    /// has one bounded lease. On forced withdrawal its pending bytes were never
    /// committed; the client's final CAS cannot subsequently report success.
    template <class Conn> bool withdraw(Conn& tcp, uint64_t now, bool force = false) {
        if (!active_)
            return true;
        __atomic_store_n(&header_->withdrawing, 1u, __ATOMIC_SEQ_CST);
        auto pos = __atomic_load_n(&cursor_->position, __ATOMIC_ACQUIRE);
        for (;;) {
            if ((pos & receive::busy) && pos != receive::closed && !force) {
                if (!expiry_)
                    expiry_ = now + 5000000000ull;
                if (now < expiry_)
                    return false;
                poisoned_ = true;
            }
            if (__atomic_compare_exchange_n(&cursor_->position, &pos, receive::closed, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
            // Once withdrawing is visible a conforming client can only finish
            // its current claim. A hostile peer cannot spin the packet owner.
            if (!force) {
                if (!expiry_)
                    expiry_ = now + 5000000000ull;
                if (now < expiry_)
                    return false;
            }
            pos = __atomic_exchange_n(&cursor_->position, receive::closed, __ATOMIC_ACQ_REL);
            break;
        }
        if (!account(pos & ~receive::busy, tcp))
            poisoned_ = true;
        active_ = false;
        expiry_ = 0;
        return true;
    }

    template <class Conn> void detach(Conn& tcp, uint64_t now) {
        withdraw(tcp, now, true);
        *this = {};
    }

    /** Collect the committed prefix and append new bytes to untouched space.
     * The owner never overwrites a published range until its epoch closes. */
    template <class Conn> void refresh(Conn& tcp) {
        if (!cursor_ || poisoned_ || expiry_)
            return;
        if (active_) {
            const auto pos = __atomic_load_n(&cursor_->position, __ATOMIC_ACQUIRE);
            if (!(pos & receive::busy) && !account(pos, tcp)) {
                poisoned_ = true;
                withdraw(tcp, 0, true);
                return;
            }
            if (head_ == tail_)
                withdraw(tcp, 0, true);
        }
        // Keep one byte under ordinary owner control. Local consumption can
        // never clear the last readable byte behind poll's published state.
        const unsigned readable = tcp.readable();
        if (readable < 2)
            return;
        if (!active_) {
            if (tail_ >= receive::busy - capacity_ - 1) {
                poisoned_ = true;
                return;
            }
            base_ = head_ = ++tail_;
        }
        // Readers can retain the published prefix while the producer extends
        // its untouched suffix. Never reuse prefix bytes until the epoch closes.
        const unsigned published = unsigned(tail_ - head_);
        const unsigned used = unsigned(tail_ - base_);
        if (readable - 1 <= published || used == capacity_)
            return;
        const unsigned fresh = readable - 1 - published;
        const unsigned room = capacity_ - used;
        const auto copied =
            tcp.copy(receive::payload(header_) + used, fresh < room ? fresh : room, published);
        tail_ += copied;
        if (!active_)
            __atomic_store_n(&header_->start, base_, __ATOMIC_RELAXED);
        __atomic_store_n(&header_->tail, tail_, __ATOMIC_RELEASE);
        if (!active_) {
            __atomic_store_n(&header_->withdrawing, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&cursor_->position, head_, __ATOMIC_RELEASE);
        }
        active_ = true;
        if (profile::active)
            ++profile::active->values[profile::tcp_window_batches];
    }
};
}
