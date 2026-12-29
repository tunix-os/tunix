// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/virtio_sound_layout.hpp>
#include <stdint.h>

namespace sound {
namespace wire = tunix::virtio::sound;

/** One userspace owner per split ring. All descriptor addresses and writable
 * extents come from the grant, never from a device-supplied used element.
 */
class Ring {
    struct Descriptor {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    };

    struct Used {
        uint32_t id, length;
    };

    Descriptor* table_{};
    uint16_t *available_{}, *used_{};
    volatile uint16_t* door_{};
    uint64_t base_{};
    uint16_t posted_{}, collected_{}, id_{};

public:
    uint8_t* payload{};
    unsigned depth{};

    void init(uint16_t index, const wire::Region& r, uint8_t* dma, uint64_t iova, uintptr_t bar) {
        id_ = index;
        depth = r.depth;
        const auto form = tunix::virtio::RingLayout::for_depth(depth);
        table_ = reinterpret_cast<Descriptor*>(dma + r.ring);
        available_ = reinterpret_cast<uint16_t*>(dma + r.ring + form.available);
        used_ = reinterpret_cast<uint16_t*>(dma + r.ring + form.used);
        payload = dma + r.data;
        base_ = iova + r.data;
        door_ = reinterpret_cast<volatile uint16_t*>(bar + r.doorbell);
    }

    void pair(unsigned head, size_t offset, uint32_t send, uint32_t receive) {
        table_[head] = {base_ + offset, send, 1, uint16_t(head + 1)};
        table_[head + 1] = {base_ + offset + send, receive, 2, 0};
        post(head);
    }

    void receive_event(unsigned head) {
        table_[head] = {base_ + head * wire::event_bytes, wire::event_bytes, 2, 0};
        post(head);
    }

    void post(uint16_t head) {
        available_[2 + posted_ % depth] = head;
        ++posted_;
    }

    /// One release and doorbell per batch. No EVENT_IDX was negotiated.
    void kick() {
        __atomic_store_n(&available_[1], posted_, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!(__atomic_load_n(&used_[0], __ATOMIC_RELAXED) & 1))
            *door_ = id_;
    }

    int pop(uint32_t& id, uint32_t& length) {
        const auto count = uint16_t(__atomic_load_n(&used_[1], __ATOMIC_ACQUIRE) - collected_);
        if (!count)
            return 0;
        if (count > uint16_t(posted_ - collected_))
            return -1;
        const auto* elements = reinterpret_cast<const Used*>(used_ + 2);
        const auto elem = elements[collected_ % depth];
        ++collected_;
        id = elem.id;
        length = elem.length;
        return id < depth ? 1 : -1;
    }
};
} // namespace sound
