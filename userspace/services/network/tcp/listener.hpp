// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "tuple.hpp"
#include <new>
#include <pthread.h>
#include <stdlib.h>

namespace network::tcp {

/** A listener owns two demand-funded queues: pending SYNs and completed
 * children. The completed FIFO is ordered by publication under this listener's
 * lock. Flow workers keep the mutable TCP state and hold a reference until
 * their tickets retire. Established traffic takes no listener lock. */
template <class Family = IPv4Family> class BasicListener {
    using Tuple = BasicTuple<Family>;

    enum State : unsigned {
        reserved,
        preparing,
        ready,
        offered,
        offered_withdrawn,
        committed,
        withdrawn
    };

    struct Slot {
        Slot *previous{}, *next{};
        uint64_t endpoint{}, cookie{};
        Tuple tuple;
        State state = reserved;
    };

    struct Guard {
        pthread_mutex_t& lock;

        explicit Guard(pthread_mutex_t& lock) : lock(lock) {
            pthread_mutex_lock(&lock);
        }

        ~Guard() {
            pthread_mutex_unlock(&lock);
        }
    };

    pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;
    Slot *head_{}, *tail_{};
    unsigned references_ = 1, half_open_{}, completed_{}, backlog_{};
    uint64_t policy_{};
    bool closed_{}, readable_{};
    inline static uint64_t retirement_epoch_{};

    void refresh_ready() {
        __atomic_store_n(&readable_, head_ && head_->state == ready, __ATOMIC_RELEASE);
    }

    void unlink(Slot& slot) {
        if (slot.previous)
            slot.previous->next = slot.next;
        else
            head_ = slot.next;
        if (slot.next)
            slot.next->previous = slot.previous;
        else
            tail_ = slot.previous;
        slot.previous = slot.next = nullptr;
        --completed_;
    }

    void retain() {
        __atomic_add_fetch(&references_, 1u, __ATOMIC_RELAXED);
    }

    void drop() {
        if (__atomic_sub_fetch(&references_, 1u, __ATOMIC_ACQ_REL) == 0) {
            pthread_mutex_destroy(&lock_);
            this->~BasicListener();
            ::free(this);
        }
    }

public:
    class Ref {
        BasicListener* value_{};
        friend class BasicListener;

        explicit Ref(BasicListener* value) : value_(value) {}

    public:
        Ref() = default;

        Ref(const Ref& other) : value_(other.value_) {
            if (value_)
                value_->retain();
        }

        Ref(Ref&& other) : value_(other.value_) {
            other.value_ = nullptr;
        }

        Ref& operator=(Ref other) {
            auto* old = value_;
            value_ = other.value_;
            other.value_ = old;
            return *this;
        }

        ~Ref() {
            if (value_)
                value_->drop();
        }

        explicit operator bool() const {
            return value_ != nullptr;
        }

        BasicListener* operator->() const {
            return value_;
        }
    };

    /** Move-only flow reservation. Prepare reserves completed capacity before
     * the flow consumes its cached handshake state. Commit publishes a cookie
     * exactly once, even when listener close follows immediately afterward. */
    class Ticket {
        Ref owner_;
        Slot* slot_{};
        friend class BasicListener;

        Ticket(const Ref& owner, Slot& slot) : owner_(owner), slot_(&slot) {}

    public:
        Ticket() = default;
        Ticket(const Ticket&) = delete;
        Ticket& operator=(const Ticket&) = delete;

        Ticket(Ticket&& other) : owner_(static_cast<Ref&&>(other.owner_)), slot_(other.slot_) {}

        Ticket& operator=(Ticket&& other) {
            if (this != &other) {
                reset();
                owner_ = static_cast<Ref&&>(other.owner_);
                slot_ = other.slot_;
            }
            return *this;
        }

        ~Ticket() {
            reset();
        }

        explicit operator bool() const {
            return bool(owner_);
        }

        bool active() const {
            return owner_ && !owner_->closed() &&
                   __atomic_load_n(&slot_->state, __ATOMIC_ACQUIRE) != withdrawn;
        }

        static uint64_t retirement_epoch() {
            return __atomic_load_n(&retirement_epoch_, __ATOMIC_ACQUIRE);
        }

        bool prepare() {
            if (!owner_)
                return false;
            Guard guard(owner_->lock_);
            if (owner_->closed() || slot_->state != reserved ||
                owner_->completed_ >= owner_->backlog_)
                return false;
            ++owner_->completed_;
            __atomic_store_n(&slot_->state, preparing, __ATOMIC_RELEASE);
            return true;
        }

        void cancel_prepare() {
            Guard guard(owner_->lock_);
            --owner_->completed_;
            __atomic_store_n(&slot_->state, reserved, __ATOMIC_RELEASE);
        }

        bool complete(uint64_t endpoint, const Tuple& tuple) {
            if (!owner_ || !endpoint)
                return false;
            Guard guard(owner_->lock_);
            if (owner_->closed() || slot_->state != preparing)
                return false;
            --owner_->half_open_;
            slot_->endpoint = endpoint;
            slot_->tuple = tuple;
            slot_->previous = owner_->tail_;
            if (owner_->tail_)
                owner_->tail_->next = slot_;
            else
                owner_->head_ = slot_;
            owner_->tail_ = slot_;
            __atomic_store_n(&slot_->state, ready, __ATOMIC_RELEASE);
            owner_->refresh_ready();
            return true;
        }

        /** An in-flight accept may still commit or cancel after withdrawal. */
        void withdraw() {
            if (!owner_)
                return;
            Guard guard(owner_->lock_);
            if (slot_->state == ready) {
                owner_->unlink(*slot_);
                __atomic_store_n(&slot_->state, withdrawn, __ATOMIC_RELEASE);
                owner_->refresh_ready();
            } else if (slot_->state == offered)
                __atomic_store_n(&slot_->state, offered_withdrawn, __ATOMIC_RELEASE);
        }

        uint64_t policy() const {
            return owner_ ? owner_->policy() : 0;
        }

        uint64_t accepted() const {
            return owner_ ? __atomic_load_n(&slot_->cookie, __ATOMIC_ACQUIRE) : 0;
        }

        void reset() {
            if (!owner_)
                return;
            {
                Guard guard(owner_->lock_);
                if (slot_->state == reserved || slot_->state == preparing) {
                    --owner_->half_open_;
                    if (slot_->state == preparing)
                        --owner_->completed_;
                } else if (slot_->state != withdrawn && slot_->state != committed) {
                    owner_->unlink(*slot_);
                    owner_->refresh_ready();
                }
            }
            slot_->~Slot();
            ::free(slot_);
            slot_ = nullptr;
            owner_ = {};
        }
    };

    struct Offer {
        uint64_t endpoint{};
        Tuple tuple;
    };

    static Ref create() {
        void* storage = malloc(sizeof(BasicListener));
        return storage ? Ref(new (storage) BasicListener) : Ref{};
    }

    bool closed() const {
        return __atomic_load_n(&closed_, __ATOMIC_ACQUIRE);
    }

    void close() {
        Guard guard(lock_);
        if (!closed()) {
            __atomic_store_n(&closed_, true, __ATOMIC_RELEASE);
            __atomic_add_fetch(&retirement_epoch_, uint64_t(1), __ATOMIC_RELEASE);
        }
    }

    uint64_t policy() const {
        return __atomic_load_n(&policy_, __ATOMIC_ACQUIRE);
    }

    void configure(unsigned backlog, bool keepalive, bool nodelay, bool reuse = false,
                   unsigned receive_target = 0) {
        Guard guard(lock_);
        backlog_ = backlog;
        // Publish inheritance settings together. Capacity has its own lock.
        __atomic_store_n(&policy_,
                         (unsigned(keepalive) << 8) | (unsigned(nodelay) << 9) |
                             (unsigned(reuse) << 10) | (uint64_t(receive_target) << 11),
                         __ATOMIC_RELEASE);
    }

    static Ticket reserve(const Ref& owner) {
        if (!owner)
            return {};
        {
            Guard guard(owner->lock_);
            if (owner->closed() || owner->half_open_ >= owner->backlog_ ||
                owner->completed_ >= owner->backlog_)
                return {};
            ++owner->half_open_;
        }
        if (void* storage = malloc(sizeof(Slot))) {
            Ticket result(owner, *new (storage) Slot{});
            if (result.active())
                return result;
            return {}; // Close raced allocation. The local ticket returns its charge.
        }
        Guard guard(owner->lock_);
        --owner->half_open_;
        return {};
    }

    bool readable() const {
        return !closed() && __atomic_load_n(&readable_, __ATOMIC_ACQUIRE);
    }

    bool offer(Offer& result) {
        Guard guard(lock_);
        if (closed() || !head_ || head_->state != ready)
            return false;
        __atomic_store_n(&head_->state, offered, __ATOMIC_RELEASE);
        refresh_ready();
        result = {head_->endpoint, head_->tuple};
        return true;
    }

    bool finish(const Offer& offer, uint64_t cookie) {
        Guard guard(lock_);
        if (closed() || !head_ || head_->endpoint != offer.endpoint ||
            (head_->state != offered && head_->state != offered_withdrawn))
            return false;
        auto& slot = *head_;
        if (!cookie && slot.state == offered)
            __atomic_store_n(&slot.state, ready, __ATOMIC_RELEASE);
        else {
            unlink(slot);
            // A committed flow must see its cookie before a retired latch.
            // Publish a distinct state so active() never mistakes it for withdrawal.
            __atomic_store_n(&slot.state, cookie ? committed : withdrawn, __ATOMIC_RELEASE);
            if (cookie)
                __atomic_store_n(&slot.cookie, cookie, __ATOMIC_RELEASE);
        }
        refresh_ready();
        return true;
    }
};

using Listener = BasicListener<>;
using Listener6 = BasicListener<IPv6Family>;
}
