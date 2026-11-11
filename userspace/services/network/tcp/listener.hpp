#pragma once
#include "tuple.hpp"
#include <new>
#include <stdlib.h>

namespace network::tcp {

/** One listener's bounded cross-owner admission and accept ledger.
 * Producers own individual tickets through SYN, completed child and accept.
 * Only the listener owner may offer/finish or change policy/close admission.
 * No protocol callback, allocation or mutex occurs in reserve/complete/finish.
 * Directory publication, cache entries and unaccepted children retain references;
 * final reclamation is legal only after their pointers have been relinquished.
 */
template <class Family = IPv4Family> class BasicListener {
    using Tuple = BasicTuple<Family>;
    enum State : unsigned { free, reserved, ready, offered, committed, withdrawn, offered_withdrawn };

    struct Slot {
        unsigned state{};
        uint64_t endpoint{}, order{}, cookie{};
        Tuple tuple;
    } slots_[32];

    unsigned references_ = 1, used_{}, policy_{};
    bool closed_{};

    void retain() {
        __atomic_add_fetch(&references_, 1u, __ATOMIC_RELAXED);
    }

    void drop() {
        if (__atomic_sub_fetch(&references_, 1u, __ATOMIC_ACQ_REL) == 0) {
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

    /** Move-only reservation, owned by a single flow worker. Reset requires no
     * active accept consumer, or closed admission, or observed commit. A ready
     * child therefore stays retained even if its TCP peer resets before accept.
     */
    class Ticket {
        Ref owner_;
        unsigned slot_{};
        friend class BasicListener;

        Ticket(const Ref& owner, unsigned slot) : owner_(owner), slot_(slot) {}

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
                   __atomic_load_n(&owner_->slots_[slot_].state, __ATOMIC_ACQUIRE) != withdrawn;
        }

        /** Configuration barrier with the listener owner paused. An existing
         * accept copyout can still commit or cancel its exact offer. */
        void withdraw() {
            if (!owner_)
                return;
            auto& state = owner_->slots_[slot_].state;
            const auto current = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
            if (current == ready || current == offered)
                __atomic_store_n(&state, unsigned(current == ready ? withdrawn : offered_withdrawn),
                                 __ATOMIC_RELEASE);
        }

        unsigned policy() const {
            return owner_ ? owner_->policy() : 0;
        }

        bool complete(uint64_t endpoint, const Tuple& tuple, uint64_t order) {
            if (!active() || !endpoint || !order)
                return false;
            auto& slot = owner_->slots_[slot_];
            if (__atomic_load_n(&slot.state, __ATOMIC_RELAXED) != reserved)
                return false;
            slot.endpoint = endpoint;
            slot.tuple = tuple;
            slot.order = order;
            slot.cookie = 0;
            __atomic_store_n(&slot.state, unsigned(ready), __ATOMIC_RELEASE);
            return true;
        }

        // Commit wins over a later listener close. The child must adopt its
        // cookie before dropping the ticket or testing the closed latch.
        uint64_t accepted() const {
            if (!owner_)
                return 0;
            const auto& slot = owner_->slots_[slot_];
            return __atomic_load_n(&slot.state, __ATOMIC_ACQUIRE) == committed ? slot.cookie : 0;
        }

        void reset() {
            if (!owner_)
                return;
            __atomic_store_n(&owner_->slots_[slot_].state, unsigned(free), __ATOMIC_RELEASE);
            __atomic_sub_fetch(&owner_->used_, 1u, __ATOMIC_RELEASE);
            owner_ = {};
        }
    };

    struct Offer {
        uint64_t endpoint{}, order{};
        Tuple tuple;
        unsigned slot{};
    };

    static Ref create() {
        void* storage = malloc(sizeof(BasicListener));
        return storage ? Ref(new (storage) BasicListener) : Ref{};
    }

    bool closed() const {
        return __atomic_load_n(&closed_, __ATOMIC_ACQUIRE);
    }

    void close() {
        __atomic_store_n(&closed_, true, __ATOMIC_RELEASE);
    }

    unsigned policy() const {
        return __atomic_load_n(&policy_, __ATOMIC_ACQUIRE);
    }

    void configure(unsigned backlog, bool keepalive, bool nodelay, bool reuse = false,
                   unsigned receive_target = 0) {
        // Bits 11..31 hold the optional 21-bit receive target (up to 1 MiB).
        // One publication keeps cross-owner listener inheritance coherent.
        if (receive_target > 1048576) __builtin_trap();
        const unsigned limit = backlog < 1 ? 1 : backlog > 32 ? 32 : backlog;
        __atomic_store_n(&policy_,
                         limit | (unsigned(keepalive) << 8) | (unsigned(nodelay) << 9) |
                             (unsigned(reuse) << 10) | (receive_target << 11),
                         __ATOMIC_RELEASE);
    }

    static Ticket reserve(const Ref& owner) {
        if (!owner || owner->closed())
            return {};
        auto used = __atomic_load_n(&owner->used_, __ATOMIC_RELAXED);
        do {
            if (used >= (owner->policy() & 63))
                return {};
        } while (!__atomic_compare_exchange_n(&owner->used_, &used, used + 1, false,
                                              __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
        for (unsigned i = 0; i < 32; ++i) {
            unsigned expected = free;
            if (__atomic_compare_exchange_n(&owner->slots_[i].state, &expected, unsigned(reserved),
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                Ticket ticket(owner, i);
                if (ticket.active())
                    return ticket;
                return {}; // Local ticket returns its reservation on close.
            }
        }
        __atomic_sub_fetch(&owner->used_, 1u, __ATOMIC_RELEASE);
        return {};
    }

    bool readable() const {
        if (closed())
            return false;
        for (const auto& slot : slots_)
            if (__atomic_load_n(&slot.state, __ATOMIC_ACQUIRE) == ready)
                return true;
        return false;
    }

    bool offer(Offer& result) {
        if (closed())
            return false;
        bool found = false;
        // Claim before reading immutable metadata. Only this owner consumes;
        // a producer cannot retire an offered child while admission stays open.
        for (unsigned i = 0; i < 32; ++i) {
            unsigned expected = ready;
            auto& slot = slots_[i];
            if (!__atomic_compare_exchange_n(&slot.state, &expected, unsigned(offered), false,
                                             __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                continue;
            if (!found || slot.order < result.order) {
                if (found)
                    __atomic_store_n(&slots_[result.slot].state, unsigned(ready), __ATOMIC_RELEASE);
                result = {slot.endpoint, slot.order, slot.tuple, i};
                found = true;
            } else
                __atomic_store_n(&slot.state, unsigned(ready), __ATOMIC_RELEASE);
        }
        return found;
    }

    bool finish(const Offer& offer, uint64_t cookie) {
        if (closed() || offer.slot >= 32)
            return false;
        auto& slot = slots_[offer.slot];
        const auto state = __atomic_load_n(&slot.state, __ATOMIC_ACQUIRE);
        if ((state != offered && state != offered_withdrawn) || slot.endpoint != offer.endpoint)
            return false;
        slot.cookie = cookie;
        const auto next = cookie ? committed : state == offered_withdrawn ? withdrawn : ready;
        __atomic_store_n(&slot.state, unsigned(next), __ATOMIC_RELEASE);
        return true;
    }
};
using Listener = BasicListener<>;
using Listener6 = BasicListener<IPv6Family>;
}
