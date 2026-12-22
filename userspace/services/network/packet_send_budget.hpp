// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>

namespace network::runtime {
/** One UDP socket's queued handoff credit. The socket's worker changes the
 * limit and charges packets. Remote final drops may return bytes after close. */
class PacketSendBudget {
public:
    struct Account {
        size_t bytes{};
        size_t refs = 1; // Socket and one reference per charged packet.

        void put() {
            if (!__atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL))
                free(this);
        }

        void release(size_t charge) {
            __atomic_fetch_sub(&bytes, charge, __ATOMIC_RELEASE);
            put();
        }
    };

private:
    Account* account_{};
    size_t limit_ = 212992;

public:
    PacketSendBudget() = default;
    PacketSendBudget(const PacketSendBudget&) = delete;
    PacketSendBudget& operator=(const PacketSendBudget&) = delete;

    ~PacketSendBudget() {
        if (account_)
            account_->put();
    }

    size_t limit() const {
        return limit_;
    }

    void limit(size_t bytes) {
        limit_ = bytes;
    }

    bool writable() const {
        return !account_ || __atomic_load_n(&account_->bytes, __ATOMIC_ACQUIRE) < limit_;
    }

    int charge(size_t bytes, Account*& owner) {
        if (!writable())
            return EAGAIN;
        if (!account_) {
            account_ = static_cast<Account*>(malloc(sizeof(Account)));
            if (!account_)
                return ENOMEM;
            *account_ = {};
        }
        // Admission checks current occupancy. One indivisible datagram may
        // cross the threshold, after which subsequent submissions wait.
        __atomic_add_fetch(&account_->refs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&account_->bytes, bytes, __ATOMIC_RELAXED);
        owner = account_;
        return 0;
    }
};
}
