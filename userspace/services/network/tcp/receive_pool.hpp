// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace network::tcp {
class ReceivePool;

/** Private mutable TCP backing; never published to a NIC or application.
 * Presence bits, rather than payload initialization, authorize reads. The pool
 * clears them at checkout; a connection clears consumed chunks before reuse. */
struct ReceiveChunk {
    static constexpr unsigned bytes = 16384;
    ReceiveChunk* next{};
    ReceivePool* owner{};
    bool borrowed{};
    uint8_t present[bytes / 8];
    alignas(uint64_t) uint8_t data[bytes];
};

/** Linux tcp_mem high watermark, expressed as bytes on Tunix managed RAM. */
constexpr uint64_t default_receive_budget(uint64_t pages, uint64_t page_bytes) {
    auto pressure = pages / 16;
    if (pressure < 128)
        pressure = 128;
    const auto high = pressure / 4 * 6;
    return page_bytes && high > UINT64_MAX / page_bytes ? UINT64_MAX : high * page_bytes;
}

/** Shared process budget. Only refill workers charge/release actual allocations;
 * packet owners take prepaid chunks without modifying this shared cache line. */
class ReceiveBudget {
    uint64_t limit_, charged_{}, denied_{};

public:
    explicit ReceiveBudget(uint64_t bytes) : limit_(bytes) {}

    ReceiveBudget(const ReceiveBudget&) = delete;
    ReceiveBudget& operator=(const ReceiveBudget&) = delete;

    bool acquire() {
        auto used = __atomic_load_n(&charged_, __ATOMIC_RELAXED);
        const auto limit = __atomic_load_n(&limit_, __ATOMIC_ACQUIRE);
        do {
            if (used > limit || sizeof(ReceiveChunk) > limit - used) {
                __atomic_fetch_add(&denied_, 1ull, __ATOMIC_RELAXED);
                return false;
            }
        } while (!__atomic_compare_exchange_n(&charged_, &used, used + sizeof(ReceiveChunk), false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
        return true;
    }

    bool room() const {
        const auto used = __atomic_load_n(&charged_, __ATOMIC_ACQUIRE);
        const auto limit = __atomic_load_n(&limit_, __ATOMIC_ACQUIRE);
        return used <= limit && sizeof(ReceiveChunk) <= limit - used;
    }

    void release() {
        __atomic_fetch_sub(&charged_, sizeof(ReceiveChunk), __ATOMIC_RELEASE);
    }

    uint64_t charged() const {
        return __atomic_load_n(&charged_, __ATOMIC_ACQUIRE);
    }

    uint64_t limit() const {
        return __atomic_load_n(&limit_, __ATOMIC_ACQUIRE);
    }

    uint64_t denied() const {
        return __atomic_load_n(&denied_, __ATOMIC_RELAXED);
    }

    /// Target reduction does not revoke existing charges or in-flight claims.
    void limit(uint64_t bytes) {
        __atomic_store_n(&limit_, bytes, __ATOMIC_RELEASE);
    }
};

/** One logical owner's chunk cache and its refill-worker mailbox.
 * take/give/request/collect/close belong to the owner. service belongs to one
 * refill worker. The caller supplies notification and joins the worker before
 * destruction. Mailboxes transfer entire private lists with release/acquire;
 * neither side modifies a list after publication. There are no connection
 * pointers in asynchronous messages, so late refills cannot resurrect sockets.
 * Runtime lifetime rules are documented in docs/network-tcp.md. */
class ReceivePool {
    ReceiveBudget& budget_;
    ReceiveChunk *free_{}, *incoming_{}, *retiring_{};
    unsigned cached_{}, borrowed_{}, requested_{};
    bool closed_{}, refill_outstanding_{}; // Owner-only through collection.
    bool refill_complete_{};               // Helper releases after publishing the whole batch.
    void (*notify_)(void*){};
    void* context_{};
    uint64_t growth_{}, growth_denied_{}, zero_windows_{};
    uint64_t requested_at_{}, refill_work_ns_{}, refill_max_delay_ns_{}, reclaimed_{};
    uint64_t (*clock_)(void*){};

    static void publish(ReceiveChunk*& mailbox, ReceiveChunk* list) {
        if (!list)
            return;
        auto* tail = list;
        while (tail->next)
            tail = tail->next;
        auto* old = __atomic_load_n(&mailbox, __ATOMIC_RELAXED);
        do {
            tail->next = old;
        } while (!__atomic_compare_exchange_n(&mailbox, &old, list, false, __ATOMIC_RELEASE,
                                              __ATOMIC_RELAXED));
    }

    unsigned retire(ReceiveChunk* list) {
        unsigned count = 0;
        while (list) {
            ++count;
            auto* next = list->next;
            ::free(list);
            budget_.release();
            list = next;
        }
        return count;
    }

public:
    /** Move-only reservation for a half-open SYN. It funds the raw SYNACK
     * promise without allocating a full connection. Promotion returns the chunks
     * immediately before constructing the receive ring on the same owner. */
    class Reservation {
        ReceivePool* pool_{};
        ReceiveChunk* list_{};

    public:
        Reservation() = default;

        Reservation(ReceivePool& pool, unsigned chunks) {
            if (!chunks || pool.closed_)
                return;
            if (pool.cached() < chunks) {
                pool.request(chunks - pool.cached());
                return;
            }
            pool_ = &pool;
            while (chunks--) {
                auto* chunk = pool.take();
                chunk->next = list_;
                list_ = chunk;
            }
        }

        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;

        Reservation(Reservation&& other) {
            *this = static_cast<Reservation&&>(other);
        }

        Reservation& operator=(Reservation&& other) {
            if (this != &other) {
                reset();
                pool_ = other.pool_;
                list_ = other.list_;
                other.pool_ = nullptr;
                other.list_ = nullptr;
            }
            return *this;
        }

        ~Reservation() {
            reset();
        }

        explicit operator bool() const {
            return pool_ != nullptr;
        }

        void reset() {
            while (list_) {
                auto* chunk = list_;
                list_ = chunk->next;
                pool_->give(chunk);
            }
            pool_ = nullptr;
        }
    };

    using Allocate = void* (*)(size_t);

    explicit ReceivePool(ReceiveBudget& budget, void (*notify)(void*) = nullptr,
                         void* context = nullptr, uint64_t (*clock)(void*) = nullptr)
        : budget_(budget), notify_(notify), context_(context), clock_(clock) {}

    ReceivePool(const ReceivePool&) = delete;
    ReceivePool& operator=(const ReceivePool&) = delete;

    ~ReceivePool() {
        // Teardown is quiescent: no owner, refiller or connection may survive.
        if (borrowed_)
            __builtin_trap();
        close();
        service();
    }

    void collect() {
        if (!refill_outstanding_ || !__atomic_load_n(&refill_complete_, __ATOMIC_ACQUIRE))
            return;
        __atomic_store_n(&refill_complete_, false, __ATOMIC_RELAXED);
        refill_outstanding_ = false;
        auto* list = __atomic_exchange_n(&incoming_, nullptr, __ATOMIC_ACQUIRE);
        while (list) {
            auto* next = list->next;
            list->next = free_;
            free_ = list;
            ++cached_;
            list = next;
        }
    }

    /// Request up to this many additional cached chunks. Caller wakes refiller.
    void request(unsigned chunks) {
        // Reclaim wakes owners when budget becomes available. Do not enqueue
        // futile work (or read a clock) on every packet turn under pressure.
        if (closed_ || refill_outstanding_ || !chunks || !budget_.room())
            return;
        // A batch remains outstanding while the helper prefaults it, even
        // after the helper has consumed the request word. The next owner turn
        // collects and recomputes the deficit from actual free chunks.
        refill_outstanding_ = true;
        if (clock_)
            __atomic_store_n(&requested_at_, clock_(context_), __ATOMIC_RELAXED);
        __atomic_store_n(&requested_, chunks, __ATOMIC_RELEASE);
        if (notify_)
            notify_(context_);
    }

    /// No allocation or wait. Only the receiving owner touches borrowed chunks.
    ReceiveChunk* take() {
        if (closed_ || !free_)
            return nullptr;
        auto* chunk = free_;
        free_ = chunk->next;
        --cached_;
        ++borrowed_;
        chunk->next = nullptr;
        if (chunk->borrowed)
            __builtin_trap();
        chunk->borrowed = true;
        memset(chunk->present, 0, sizeof(chunk->present));
        return chunk;
    }

    void give(ReceiveChunk* chunk) {
        if (!chunk || chunk->owner != this || !chunk->borrowed || !borrowed_ || closed_)
            __builtin_trap();
        --borrowed_;
        chunk->borrowed = false;
        chunk->next = free_;
        free_ = chunk;
        ++cached_;
    }

    /// Retire cached surplus; borrowed credit is never revoked by trimming.
    void trim(unsigned keep) {
        ReceiveChunk* list = nullptr;
        while (cached_ > keep) {
            auto* chunk = free_;
            free_ = chunk->next;
            chunk->next = list;
            list = chunk;
            --cached_;
        }
        publish(retiring_, list);
        if (list && notify_ && !closed_)
            notify_(context_);
    }

    /** Refill-worker context only. Allocation and prefaulting are outside packet
     * processing. An injected allocator permits deterministic OOM validation.
     * Allocations must be free-compatible. Failure leaves no charge behind and
     * does not remove any borrowed credit. */
    bool service(Allocate allocate = malloc) {
        auto* retired = __atomic_exchange_n(&retiring_, nullptr, __ATOMIC_ACQUIRE);
        unsigned count = __atomic_load_n(&requested_, __ATOMIC_ACQUIRE);
        uint64_t requested_at = 0;
        while (count) {
            requested_at = __atomic_load_n(&requested_at_, __ATOMIC_RELAXED);
            if (__atomic_compare_exchange_n(&requested_, &count, 0u, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                break;
        }
        if (!retired && !count)
            return false;
        const auto began = clock_ ? clock_(context_) : 0;
        if (count && clock_ && began >= requested_at) {
            const auto delay = began - requested_at;
            if (delay > __atomic_load_n(&refill_max_delay_ns_, __ATOMIC_RELAXED))
                __atomic_store_n(&refill_max_delay_ns_, delay, __ATOMIC_RELAXED);
        }
        const auto reclaimed = retire(retired);
        __atomic_fetch_add(&reclaimed_, uint64_t(reclaimed), __ATOMIC_RELAXED);
        bool changed = reclaimed != 0;
        ReceiveChunk* list = nullptr;
        const bool refilling = count != 0;
        while (count-- && budget_.acquire()) {
            auto* chunk = static_cast<ReceiveChunk*>(allocate(sizeof(ReceiveChunk)));
            if (!chunk) {
                budget_.release();
                break;
            }
            // Touch every backing page now, never on the first packet arrival.
            new (chunk) ReceiveChunk{};
            // Keep the prefault requirement observable even if optimization
            // proves that payload zeroing is redundant before valid-bit writes.
            auto* backing = reinterpret_cast<volatile uint8_t*>(chunk);
            for (size_t offset = 0; offset < sizeof(*chunk); offset += 4096)
                backing[offset] = 0;
            backing[sizeof(*chunk) - 1] = 0;
            changed = true;
            chunk->owner = this;
            chunk->next = list;
            list = chunk;
        }
        publish(incoming_, list);
        if (refilling)
            __atomic_store_n(&refill_complete_, true, __ATOMIC_RELEASE);
        if (clock_) {
            const auto end = clock_(context_);
            if (end >= began)
                __atomic_fetch_add(&refill_work_ns_, end - began, __ATOMIC_RELAXED);
        }
        return changed;
    }

    /// Owner shutdown after all connections are destroyed; join refiller next.
    void close() {
        if (borrowed_)
            __builtin_trap();
        closed_ = true;
        __atomic_store_n(&requested_, 0u, __ATOMIC_RELEASE);
        collect();
        trim(0);
        // A refiller already in flight may still publish incoming_. The joined
        // destructor drains that final list without touching connection state.
    }

    /// Owner-local accounting; management reads only at the owner barrier.
    void growth(bool admitted) {
        ++(admitted ? growth_ : growth_denied_);
    }

    uint64_t growth() const {
        return growth_;
    }

    uint64_t growth_denied() const {
        return growth_denied_;
    }

    void zero_window() {
        ++zero_windows_;
    }

    uint64_t zero_windows() const {
        return zero_windows_;
    }

    uint64_t refill_work_ns() const {
        return __atomic_load_n(&refill_work_ns_, __ATOMIC_RELAXED);
    }

    uint64_t refill_max_delay_ns() const {
        return __atomic_load_n(&refill_max_delay_ns_, __ATOMIC_RELAXED);
    }

    uint64_t reclaimed() const {
        return __atomic_load_n(&reclaimed_, __ATOMIC_RELAXED);
    }

    unsigned cached() const {
        return cached_;
    }

    unsigned borrowed() const {
        return borrowed_;
    }
};
}
