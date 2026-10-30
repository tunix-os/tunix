#include <kernel/usb/reports.hpp>

namespace kernel::usb::runtime {
bool Registry::live(Handle h) const {
    return h.index < max_interfaces && h.generation && active_[h.index] &&
           descriptions_[h.index].handle.generation == h.generation;
}

bool Registry::enqueue(Event event) {
    if (sequence_ > UINT64_MAX - 2)
        return false;
    if (count_ == capacity) {
        head_ = 0;
        __atomic_store_n(&count_, 1u, __ATOMIC_RELEASE);
        events_[0] = {};
        events_[0].sequence = ++sequence_;
        events_[0].kind = EventKind::lost;
    }
    event.sequence = ++sequence_;
    events_[(head_ + count_) % capacity] = event;
    __atomic_store_n(&count_, count_ + 1, __ATOMIC_RELEASE);
    return true;
}

bool Registry::publish(unsigned index, const Description& description, Handle& handle) {
    handle = {};
    if (index >= max_interfaces || active_[index] || generation_ == UINT64_MAX ||
        !description.report_bytes || description.report_bytes > descriptor_capacity ||
        !description.packet_bytes || description.packet_bytes > report_capacity)
        return false;
    handle = {index, ++generation_};
    descriptions_[index] = description;
    descriptions_[index].handle = handle;
    active_[index] = true;
    Event event;
    event.handle = handle;
    event.kind = EventKind::attached;
    if (enqueue(event))
        return true;
    active_[index] = false;
    handle = {};
    return false;
}

bool Registry::withdraw(Handle handle) {
    if (!live(handle))
        return false;
    active_[handle.index] = false;
    Event event;
    event.handle = handle;
    event.kind = EventKind::detached;
    return enqueue(event);
}

bool Registry::report(Handle handle, const uint8_t* bytes, size_t size) {
    if (!live(handle) || !bytes || !size || size > descriptions_[handle.index].packet_bytes)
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
    if (!live(handle))
        return false;
    description = descriptions_[handle.index];
    return true;
}

bool Registry::next_interface(unsigned& cursor, Description& description) const {
    while (cursor < max_interfaces) {
        const auto index = cursor++;
        if (active_[index]) {
            description = descriptions_[index];
            return true;
        }
    }
    return false;
}

bool Registry::next(Event& event) {
    if (!count_)
        return false;
    event = events_[head_];
    head_ = (head_ + 1) % capacity;
    __atomic_store_n(&count_, count_ - 1, __ATOMIC_RELEASE);
    return true;
}
}
