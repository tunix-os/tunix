// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "receive_pool.hpp"

namespace network::tcp {
/** Producer-private overflow FIFO. Each prefaulted allocation funds metadata and
 * bytes together. Consumers still see only immutable pins on the ordinary lane. */
template <class Batch> class HandoffBacklog {
    struct Entry {
        Batch batch;
        unsigned size;
        uint8_t payload[8192];

        Entry(Batch& value, unsigned bytes) : batch(static_cast<Batch&&>(value)), size(bytes) {}
    };

    static_assert(sizeof(Entry) <= ReceiveChunk::bytes && alignof(Entry) <= alignof(uint64_t));
    ReceiveChunk *head_{}, *tail_{};

    Entry& first() {
        return *reinterpret_cast<Entry*>(head_->data);
    }

public:
    bool empty() const {
        return !head_;
    }

    bool retain(ReceivePool& pool, Batch& batch, const uint8_t* bytes, unsigned size) {
        if (size > sizeof(Entry::payload))
            return false;
        auto* chunk = pool.take();
        if (!chunk)
            return false;
        auto* entry = new (chunk->data) Entry(batch, size);
        memcpy(entry->payload, bytes, size);
        if (tail_)
            tail_->next = chunk;
        else
            head_ = chunk;
        tail_ = chunk;
        return true;
    }

    void release(ReceivePool& pool) {
        auto* old = head_;
        first().~Entry();
        head_ = old->next;
        if (!head_)
            tail_ = nullptr;
        pool.give(old);
    }

    template <class Publish> bool retry(ReceivePool& pool, Publish publish) {
        if (!head_)
            return false;
        auto& e = first();
        if (!publish(e.batch, e.payload, e.size))
            return false;
        release(pool);
        return true;
    }
};
}
