// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace network::runtime {
/** One allocator shard, with private metadata under a short native mutex.
 * Publishing makes packet bytes immutable. Pins are move-only owning references;
 * withdrawing publication does not invalidate queued/read-side pins. Final drops
 * put slots on the owner's reclaim list, never recycle storage on a remote thread.
 * Pool identity must be unique throughout the enclosing runtime's lifetime.
 */
template <unsigned Capacity, unsigned Bytes> class PacketPool {
    static_assert(Capacity && Bytes);

public:
    static constexpr unsigned payload_capacity = Bytes;

    struct Key {
        uint64_t pool{}, generation{};
        unsigned slot{};
    };

    class Pin {
    public:
        Pin() = default;

        ~Pin() {
            reset();
        }

        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;

        Pin(Pin&& other) {
            take(other);
        }

        Pin& operator=(Pin&& other) {
            if (this != &other) {
                reset();
                take(other);
            }
            return *this;
        }

        explicit operator bool() const {
            return pool_ != nullptr;
        }

        Key key() const {
            return key_;
        }

        const uint8_t* data() const {
            return pool_ ? pool_->slots_[key_.slot].data : nullptr;
        }

        unsigned size() const {
            return pool_ ? pool_->slots_[key_.slot].length : 0;
        }

        size_t allocation_bytes() const {
            return pool_ ? sizeof(Slot) : 0;
        }

        void reset() {
            if (pool_) {
                auto* pool = pool_;
                pool_ = nullptr;
                pool->release(key_);
            }
        }

    private:
        friend class PacketPool;

        Pin(PacketPool* pool, Key key) : pool_(pool), key_(key) {}

        void take(Pin& other) {
            pool_ = other.pool_;
            key_.pool = other.key_.pool;
            key_.generation = other.key_.generation;
            key_.slot = other.key_.slot;
            other.pool_ = nullptr;
        }

        PacketPool* pool_{};
        Key key_{};
    };

    explicit PacketPool(uint64_t identity, void (*notify)(void*) = nullptr, void* context = nullptr)
        : identity_(identity), notify_(notify), context_(context) {
        for (unsigned i = 0; i < Capacity; ++i)
            free_[i] = Capacity - i - 1;
    }

    ~PacketPool() {
        pthread_mutex_destroy(&mutex_);
    }

    PacketPool(const PacketPool&) = delete;
    PacketPool& operator=(const PacketPool&) = delete;

    /// Allocator owner only. Copies private input before publication; no shared
    /// mutable builder pointer escapes. Allocation failure consumes nothing.
    Pin create(const void* data, unsigned length) {
        if (length > Bytes || (length && !data))
            return {};
        unsigned index;
        Key key;
        {
            Guard guard(mutex_);
            if (closed_ || !identity_ || !free_count_)
                return {};
            index = free_[--free_count_];
            auto& slot = slots_[index];
            // Saturated slots are permanently retired rather than allowing ABA.
            if (slot.generation == UINT64_MAX)
                return {};
            ++slot.generation;
            slot.references = 1;
            slot.length = length;
            ++live_;
            key = {identity_, slot.generation, index};
        }
        // This unpublished builder reference pins the slot even if close races.
        // No payload copy or fault holds the metadata mutex.
        if (length)
            memcpy(slots_[index].data, data, length);
        return Pin(this, key);
    }

    bool publish(const Pin& pin) {
        Guard guard(mutex_);
        if (closed_ || pin.pool_ != this || !valid(pin.key_))
            return false;
        auto& slot = slots_[pin.key_.slot];
        if (slot.published || slot.references == UINT32_MAX)
            return false;
        ++slot.references;
        slot.published = true;
        return true;
    }

    /// Lookup and pin are atomic with withdrawal. Caller drops the pin outside
    /// other shard locks; a stale/nonpublished key never yields a borrowed pointer.
    Pin lookup(Key key) {
        Guard guard(mutex_);
        if (closed_ || !valid(key))
            return {};
        auto& slot = slots_[key.slot];
        if (!slot.published || slot.references == UINT32_MAX)
            return {};
        ++slot.references;
        return Pin(this, key);
    }

    bool withdraw(Key key) {
        bool retired;
        {
            Guard guard(mutex_);
            if (!valid(key) || !slots_[key.slot].published)
                return false;
            slots_[key.slot].published = false;
            retired = drop(key.slot);
        }
        if (retired && notify_)
            notify_(context_);
        return true;
    }

    /// Allocator owner only, after producers stop allocating. Existing pins may
    /// outlive close, but the pool's backing must outlive every such pin.
    void close() {
        bool retired = false;
        {
            Guard guard(mutex_);
            closed_ = true;
            for (unsigned i = 0; i < Capacity; ++i) {
                if (slots_[i].published) {
                    slots_[i].published = false;
                    retired |= drop(i);
                }
            }
        }
        if (retired && notify_)
            notify_(context_);
    }

    /// Owner-only deferred recycling, including remote final releases. Bounded
    /// and allocation-free; close + join + collect + empty is the destruction gate.
    void collect() {
        Guard guard(mutex_);
        while (retired_count_) {
            const auto index = retired_[--retired_count_];
            if (slots_[index].generation != UINT64_MAX)
                free_[free_count_++] = index;
        }
    }

    unsigned live() {
        Guard guard(mutex_);
        return live_;
    }

    unsigned available() {
        Guard guard(mutex_);
        return free_count_;
    }

private:
    struct Guard {
        pthread_mutex_t& mutex;

        explicit Guard(pthread_mutex_t& m) : mutex(m) {
            pthread_mutex_lock(&mutex);
        }

        ~Guard() {
            pthread_mutex_unlock(&mutex);
        }
    };

    struct Slot {
        uint64_t generation{};
        uint32_t references{};
        unsigned length{};
        bool published{};
        uint8_t data[Bytes]{};
    };

    bool valid(Key key) const {
        return key.pool == identity_ && key.slot < Capacity &&
               slots_[key.slot].generation == key.generation && slots_[key.slot].references;
    }

    bool drop(unsigned index) {
        if (--slots_[index].references)
            return false;
        retired_[retired_count_++] = index;
        --live_;
        // The allocator drains the whole list under this mutex. Only its
        // empty-to-nonempty edge can make a sleeping allocator runnable.
        return retired_count_ == 1;
    }

    void release(Key key) {
        bool retired;
        {
            Guard guard(mutex_);
            // Only genuine move-only pins call release; identity remains pinned.
            retired = drop(key.slot);
        }
        // Optional immutable wake target outlives all pins. Never enter a wait
        // backend while holding allocator metadata, even for a local final drop.
        if (retired && notify_)
            notify_(context_);
    }

    const uint64_t identity_;
    void (*const notify_)(void*);
    void* const context_;
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    Slot slots_[Capacity]{};
    unsigned free_[Capacity]{}, retired_[Capacity]{};
    unsigned free_count_{Capacity}, retired_count_{}, live_{};
    bool closed_{};
};
}
