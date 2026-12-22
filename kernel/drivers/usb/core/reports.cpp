// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/reports.hpp>

namespace kernel::usb::runtime {
Interface* Registry::lookup(Handle handle) const {
    auto* node = interfaces_.find(handle.index);
    auto* item = node ? static_cast<Interface*>(node->object) : nullptr;
    return item && item->description.handle.generation == handle.generation ? item : nullptr;
}

bool Registry::live(Handle handle) const {
    return lookup(handle) != nullptr;
}

void Registry::offer_block(EventBlock& block) {
    if (!spare_) {
        spare_ = &block;
        return;
    }
    block.next = retired_;
    retired_ = &block;
}

RetiredEvents Registry::retired_events() {
    const RetiredEvents result{retired_, retired_payloads_};
    retired_ = nullptr;
    retired_payloads_ = nullptr;
    return result;
}

void Registry::recycle(EventBlock& block) {
    if (&block == &initial_)
        return;
    block.next = nullptr;
    offer_block(block);
}

void Registry::discard_events() {
    // The embedded block is always first if present. Transfer the rest as
    // a chain; a long backlog never extends the IRQ-masked reset time.
    if (first_ == &initial_) {
        // The embedded block is reused immediately, so detach its large
        // allocations individually. Work under the lock stays one block.
        for (auto& row : initial_.rows)
            if (auto* payload = row.payload) {
                payload->next = retired_payloads_;
                retired_payloads_ = payload;
                row.payload = nullptr;
            }
        first_ = initial_.next;
    }
    if (first_) {
        last_->next = retired_;
        retired_ = first_;
    }
    initial_.next = nullptr;
    first_ = last_ = nullptr;
    read_ = write_ = 0;
    __atomic_store_n(&count_, size_t(0), __ATOMIC_RELEASE);
}

void Registry::append(Event& event) {
    if (!last_) {
        first_ = last_ = &initial_;
    } else if (write_ == EventBlock::entries) {
        last_->next = spare_;
        last_ = spare_;
        spare_ = nullptr;
        write_ = 0;
    }
    event.sequence = ++sequence_;
    last_->rows[write_++] = event;
    event.payload = nullptr;
    __atomic_store_n(&count_, count_ + 1, __ATOMIC_RELEASE);
}

bool Registry::enqueue(Event& event) {
    if (sequence_ > UINT64_MAX - 2)
        return false;
    // Pool one hidraw-sized backlog per live interface. A disconnect can
    // lower the budget; preserve older events until consumed or overloaded.
    const size_t sources = interfaces_.count() ? interfaces_.count() : 1;
    if (count_ >= sources * events_per_interface || needs_block()) {
        discard_events();
        Event lost;
        lost.kind = EventKind::lost;
        append(lost);
    }
    append(event);
    return true;
}

bool Registry::publish(unsigned index, Interface& item, Handle& handle) {
    handle = {};
    auto& description = item.description;
    if (index == UINT32_MAX || generation_ == UINT64_MAX || !description.report_bytes ||
        description.report_bytes > descriptor_capacity || !description.packet_bytes ||
        description.packet_bytes > tunix::hid::report_bytes ||
        description.output_bytes > tunix::hid::report_bytes ||
        !interfaces_.insert(item.node, index, &item))
        return false;
    handle = {index, ++generation_};
    description.handle = handle;
    Event event;
    event.handle = handle;
    event.kind = EventKind::attached;
    if (enqueue(event))
        return true;
    interfaces_.remove(item.node);
    handle = {};
    return false;
}

bool Registry::publish_usb(Interface& item, Handle& handle) {
    // Generation distinguishes a recycled index after disconnect. Advance the
    // cursor past occupied indices on wrap; PS/2 and the end cursor stay reserved.
    const auto first = next_usb_index_;
    do {
        const auto index = next_usb_index_;
        if (++next_usb_index_ == ps2_index)
            next_usb_index_ = 0;
        if (!interfaces_.find(index))
            return publish(index, item, handle);
    } while (next_usb_index_ != first);
    handle = {};
    return false;
}

Interface* Registry::withdraw(Handle handle) {
    auto* item = lookup(handle);
    if (!item)
        return nullptr;
    Event event;
    event.handle = handle;
    event.kind = EventKind::detached;
    return enqueue(event) && interfaces_.remove(item->node) ? item : nullptr;
}

bool Registry::report(Handle handle, const uint8_t* bytes, size_t size, ReportPayload* payload) {
    auto* item = lookup(handle);
    if (!item || !bytes || !size || size > item->description.packet_bytes)
        return false;
    Event event;
    if (size > Event::inline_bytes && !payload) {
        // Allocation pressure needs an ordered loss notification, otherwise a
        // lost release report could leave a key stuck in the input service.
        discard_events();
    } else {
        event.handle = handle;
        event.kind = EventKind::report;
        event.bytes = size;
        event.payload = payload;
        if (!payload)
            __builtin_memcpy(event.small, bytes, size);
    }
    return enqueue(event);
}

bool Registry::describe(Handle handle, Description& description) const {
    auto* item = lookup(handle);
    if (!item)
        return false;
    description = item->description;
    return true;
}

bool Registry::next_interface(unsigned& cursor, Description& description) const {
    const auto* node = interfaces_.lower_bound(cursor);
    if (!node)
        return false;
    description = static_cast<Interface*>(node->object)->description;
    cursor = description.handle.index + 1;
    return true;
}

Fetch Registry::next(Event& event, size_t capacity) {
    if (!count_)
        return Fetch::empty;
    auto& row = first_->rows[read_];
    if (row.bytes > capacity) {
        event.bytes = row.bytes;
        return Fetch::short_buffer;
    }
    event = row;
    row.payload = nullptr;
    ++read_;
    if (count_ == 1 || read_ == EventBlock::entries) {
        auto* block = first_;
        first_ = block->next;
        block->next = nullptr;
        recycle(*block);
        read_ = 0;
        if (!first_) {
            last_ = nullptr;
            write_ = 0;
        }
    }
    __atomic_store_n(&count_, count_ - 1, __ATOMIC_RELEASE);
    return Fetch::found;
}
}
