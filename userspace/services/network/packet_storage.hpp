// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "byte_budget.hpp"
#include "packet_send_budget.hpp"
#include <stdlib.h>
#include <string.h>

namespace network::runtime {
/** Owner-local allocator for immutable packet pins. Remote final drops publish
 * the backing to a reclaim list. Only the owning worker recycles it. */
class PacketStorage {
    static constexpr unsigned first_order = 8, last_order = 17;
    static constexpr unsigned classes = last_order - first_order + 1;
    // Full ordinary IPv6 packet, including the unfragmentable base header.
    static constexpr unsigned largest_packet = UINT16_MAX + 40;
    // Idle retention only. Live requests are admitted from the shared budget.
    static constexpr size_t cache_target = 256 * 1024;

    struct Packet {
        Packet* next{};
        unsigned length{}, order{};
        PacketSendBudget::Account* sender{};

        uint8_t* bytes() {
            return reinterpret_cast<uint8_t*>(this + 1);
        }

        static size_t charge(unsigned order) {
            return sizeof(Packet) + (order == last_order ? largest_packet : (size_t(1) << order));
        }

        size_t charge() const {
            return charge(order);
        }
    };

public:
    class Pin {
        friend class PacketStorage;
        PacketStorage* pool_{};
        Packet* packet_{};

        Pin(PacketStorage& pool, Packet& packet) : pool_(&pool), packet_(&packet) {}

        void take(Pin& source) {
            pool_ = source.pool_;
            packet_ = source.packet_;
            source.packet_ = nullptr;
        }

    public:
        Pin() = default;
        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;

        Pin(Pin&& source) {
            take(source);
        }

        Pin& operator=(Pin&& source) {
            if (this != &source) {
                reset();
                take(source);
            }
            return *this;
        }

        ~Pin() {
            reset();
        }

        explicit operator bool() const {
            return packet_;
        }

        const uint8_t* data() const {
            return packet_ ? packet_->bytes() : nullptr;
        }

        unsigned size() const {
            return packet_ ? packet_->length : 0;
        }

        size_t allocation_bytes() const {
            return packet_ ? packet_->charge() : 0;
        }

        /** Charge before publishing the packet to another worker. */
        int account(PacketSendBudget& budget) {
            if (!packet_ || packet_->sender)
                return EINVAL;
            return budget.charge(packet_->charge(), packet_->sender);
        }

        void reset() {
            if (!packet_)
                return;
            auto* packet = packet_;
            packet_ = nullptr;
            pool_->retire(*packet);
        }
    };

private:
    ByteBudget& budget_;
    void (*const notify_)(void*);
    void* const context_;
    Packet* retired_{};
    Packet* free_[classes]{};
    size_t cached_{}, live_{};
    bool closed_{};

    void release(Packet& packet) {
        const auto charge = packet.charge();
        free(&packet);
        budget_.release(charge);
    }

    void retire(Packet& packet) {
        if (auto* sender = packet.sender) {
            packet.sender = nullptr;
            sender->release(packet.charge());
        }
        auto* head = __atomic_load_n(&retired_, __ATOMIC_RELAXED);
        do {
            packet.next = head;
        } while (!__atomic_compare_exchange_n(&retired_, &head, &packet, true, __ATOMIC_RELEASE,
                                              __ATOMIC_RELAXED));
        __atomic_fetch_sub(&live_, 1, __ATOMIC_RELAXED);
        if (!head && notify_)
            notify_(context_);
    }

    void trim(size_t target) {
        // Return large, usually cold datagram buffers first.
        for (unsigned i = classes; i && cached_ > target; --i) {
            auto& head = free_[i - 1];
            while (head && cached_ > target) {
                auto* packet = head;
                head = packet->next;
                cached_ -= packet->charge();
                release(*packet);
            }
        }
    }

    Packet* allocate(unsigned length) {
        const unsigned order =
            length > (1u << first_order) ? 32 - unsigned(__builtin_clz(length - 1)) : first_order;
        if (closed_ || length > largest_packet)
            return nullptr;
        auto& head = free_[order - first_order];
        if (head) {
            auto* packet = head;
            head = packet->next;
            cached_ -= packet->charge();
            return packet;
        }
        const auto charge = Packet::charge(order);
        if (!budget_.charge(charge)) {
            trim(0);
            if (!budget_.charge(charge))
                return nullptr;
        }
        auto* packet = static_cast<Packet*>(malloc(charge));
        if (!packet) {
            budget_.release(charge);
            return nullptr;
        }
        *packet = {nullptr, 0, order};
        return packet;
    }

public:
    explicit PacketStorage(ByteBudget& budget, void (*notify)(void*) = nullptr,
                           void* context = nullptr)
        : budget_(budget), notify_(notify), context_(context) {}

    PacketStorage(const PacketStorage&) = delete;
    PacketStorage& operator=(const PacketStorage&) = delete;

    ~PacketStorage() {
        close();
        collect();
    }

    /** The owner fills a private buffer before the move-only pin is published. */
    template <class Fill> Pin build(unsigned length, Fill fill) {
        auto* packet = allocate(length);
        if (!packet)
            return {};
        if (!fill(packet->bytes(), length)) {
            release(*packet);
            return {};
        }
        packet->length = length;
        __atomic_fetch_add(&live_, 1, __ATOMIC_RELAXED);
        return Pin(*this, *packet);
    }

    Pin create(const void* data, unsigned length) {
        if (length && !data)
            return {};
        return build(length, [&](uint8_t* bytes, unsigned size) {
            if (size)
                memcpy(bytes, data, size);
            return true;
        });
    }

    /// Only the owner initiates collection, after observing remote publications.
    void collect() {
        auto* retired = __atomic_exchange_n(&retired_, nullptr, __ATOMIC_ACQUIRE);
        const auto target = closed_ || budget_.used() > budget_.limit() ? size_t(0) : cache_target;
        while (retired) {
            auto* packet = retired;
            retired = retired->next;
            const auto charge = packet->charge();
            if (cached_ + charge <= target) {
                auto& head = free_[packet->order - first_order];
                packet->next = head;
                head = packet;
                cached_ += charge;
            } else {
                release(*packet);
            }
        }
        trim(target);
    }

    bool available() const {
        const auto used = budget_.used(), limit = budget_.limit();
        return !closed_ &&
               (cached_ || (used <= limit && sizeof(Packet) + (1u << first_order) <= limit - used));
    }

    size_t live() const {
        return __atomic_load_n(&live_, __ATOMIC_RELAXED);
    }

    /// Allocation has stopped. All outstanding pins must retire before destruction.
    void close() {
        closed_ = true;
    }
};
}
