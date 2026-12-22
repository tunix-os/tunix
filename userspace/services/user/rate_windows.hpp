// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/internal/object_index.hpp>
#include <stdlib.h>
#include <new>

namespace service::users {
/// Dispatcher-owned authentication windows, indexed by the trusted invoking UID.
/// The fixed window duration makes insertion order also expiration order.
class RateWindows {
public:
    RateWindows() = default;
    RateWindows(const RateWindows&) = delete;
    RateWindows& operator=(const RateWindows&) = delete;

    ~RateWindows() {
        while (first_)
            remove_first();
    }

    bool admit(uint32_t uid, uint64_t now, uint64_t window, unsigned limit) {
        expire(now);
        auto* node = index_.find(uid);
        auto* rate = node ? static_cast<Rate*>(node->object) : nullptr;
        if (!rate) {
            void* memory = malloc(sizeof(Rate));
            if (!memory)
                return false;
            rate = new (memory) Rate{};
            rate->expires = window > UINT64_MAX - now ? UINT64_MAX : now + window;
            if (!index_.insert(rate->index, uid, rate)) {
                free(rate);
                return false;
            }
            *tail_ = rate;
            tail_ = &rate->next;
        }
        if (rate->attempts >= limit)
            return false;
        ++rate->attempts;
        return true;
    }

    void expire(uint64_t now) {
        while (first_ && first_->expires <= now)
            remove_first();
    }

    uint64_t deadline() const {
        return first_ ? first_->expires : UINT64_MAX;
    }

private:
    struct Rate {
        tunix::internal::ObjectNode index;
        Rate* next = nullptr;
        uint64_t expires = 0;
        unsigned attempts = 0;
    };

    tunix::internal::ObjectIndex index_;
    Rate* first_ = nullptr;
    Rate** tail_ = &first_;

    void remove_first() {
        auto* rate = first_;
        first_ = rate->next;
        if (!first_)
            tail_ = &first_;
        index_.remove(rate->index);
        free(rate);
    }
};
}
