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

EventBlock* Registry::retired_blocks() {
    auto* blocks = retired_;
    retired_ = nullptr;
    return blocks;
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
    if (first_ == &initial_)
        first_ = initial_.next;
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
    __atomic_store_n(&count_, count_ + 1, __ATOMIC_RELEASE);
}

bool Registry::enqueue(Event event) {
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
    if (index == UINT32_MAX || generation_ == UINT64_MAX ||
        !description.report_bytes || description.report_bytes > descriptor_capacity ||
        !description.packet_bytes || description.packet_bytes > report_capacity ||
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

bool Registry::report(Handle handle, const uint8_t* bytes, size_t size) {
    auto* item = lookup(handle);
    if (!item || !bytes || !size || size > item->description.packet_bytes)
        return false;
    Event event;
    event.handle = handle;
    event.kind = EventKind::report;
    event.bytes = size;
    for (size_t i = 0; i < size; ++i)
        event.data[i] = bytes[i];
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

bool Registry::next(Event& event) {
    if (!count_)
        return false;
    event = first_->rows[read_++];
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
    return true;
}
}
