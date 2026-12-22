// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"

namespace kernel::userfs {
struct Block {
    task_resource::Ticket charge;
    Block* next;
    unsigned order;
};

bool Buffer::allocate(size_t count, BufferPool* reuse) {
    if (!count || block || count > UINT16_MAX * page)
        return false;
    unsigned order = 0;
    if (reuse) {
        // Keep independent pools for short reads and streaming windows.
        // Reusing a block never increases the caller's visible capacity.
        while ((page << order) < count)
            ++order;
        LockedIrq guard(reuse->lock);
        block = reuse->spare[order];
        if (block)
            reuse->spare[order] = block->next;
    }
    if (!block) {
        const size_t total = sizeof(Block) + (reuse ? page << order : count);
        task_resource::Ticket ticket;
        if (task_resource::reserve(ticket, task_resource::Kind::metadata,
                                   task_resource::Origin::user,
                                   total) != task_resource::Error::none)
            return false;
        auto* storage = memory::allocate(total, alignof(Block));
        if (!storage)
            return false;
        ticket.commit();
        block = new (storage) Block{static_cast<task_resource::Ticket&&>(ticket), nullptr, order};
    }
    pool = reuse;
    size = count;
    bytes = reinterpret_cast<uint8_t*>(block + 1);
    return true;
}

Buffer::~Buffer() {
    if (!pool) {
        destroy(block);
        return;
    }
    LockedIrq guard(pool->lock);
    auto& head = pool->spare[block->order];
    block->next = head;
    head = block;
}

void BufferPool::reclaim() {
    for (auto& head : spare) {
        Block* batch;
        {
            LockedIrq guard(lock);
            batch = head;
            head = nullptr;
        }
        while (batch) {
            auto* next = batch->next;
            destroy(batch);
            batch = next;
        }
    }
}
}
