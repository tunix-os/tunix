// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/outputs.hpp>

namespace kernel::usb::runtime {
bool Outputs::submit(uint64_t owner, Slot& slot, uint64_t& ticket) {
    ticket = 0;
    if (!owner || !slot.output.data || !slot.output.bytes ||
        slot.output.bytes > tunix::hid::report_bytes || generation_ == UINT64_MAX)
        return false;
    const auto id = ++generation_;
    slot.owner = owner;
    slot.state = Slot::queued;
    slot.output.ticket = id;
    tickets_.insert(slot.ticket_node, id, &slot);
    // FIFO within a controller. An unrelated controller never scans this queue.
    queued_.insert(slot.queue_node,
                   (static_cast<unsigned __int128>(slot.output.route.controller) << 64) | id,
                   &slot);
    ticket = id;
    return true;
}

bool Outputs::take(unsigned controller, Output& output) {
    auto* node = queued_.lower_bound(static_cast<unsigned __int128>(controller) << 64);
    if (!node)
        return false;
    auto& slot = *static_cast<Slot*>(node->object);
    if (slot.output.route.controller != controller)
        return false;
    queued_.remove(*node);
    slot.state = Slot::running;
    output = slot.output;
    return true;
}

bool Outputs::complete(uint64_t ticket, long result, Slot*& retired) {
    retired = nullptr;
    auto* node = tickets_.find(ticket);
    if (!node)
        return false;
    auto& slot = *static_cast<Slot*>(node->object);
    if (slot.state != Slot::running)
        return false;
    slot.result = result;
    slot.state = Slot::done;
    if (!slot.owner) {
        tickets_.remove(*node);
        retired = &slot;
    }
    return true;
}

Outputs::Slot* Outputs::collect(uint64_t owner, uint64_t ticket, long& result) {
    auto* node = tickets_.find(ticket);
    if (!owner || !node)
        return nullptr;
    auto& slot = *static_cast<Slot*>(node->object);
    if (slot.owner != owner || slot.state != Slot::done)
        return nullptr;
    tickets_.remove(*node);
    result = slot.result;
    return &slot;
}

Outputs::Slot* Outputs::retire(uint64_t owner) {
    Slot* retired = nullptr;
    for (auto* node = tickets_.lower_bound(0); node;) {
        auto& slot = *static_cast<Slot*>(node->object);
        node = tickets_.lower_bound(node->key + 1);
        if (!owner || slot.owner != owner)
            continue;
        slot.owner = 0;
        if (slot.state == Slot::running)
            continue;
        if (slot.state == Slot::queued)
            queued_.remove(slot.queue_node);
        tickets_.remove(slot.ticket_node);
        slot.retired_next = retired;
        retired = &slot;
    }
    return retired;
}

void Outputs::withdraw(Handle handle, long result) {
    for (auto* node = queued_.lower_bound(0); node;) {
        auto& slot = *static_cast<Slot*>(node->object);
        node = queued_.lower_bound(node->key + 1);
        if (slot.output.interface.index != handle.index ||
            slot.output.interface.generation != handle.generation)
            continue;
        queued_.remove(slot.queue_node);
        slot.result = result;
        slot.state = Slot::done;
    }
}
}
