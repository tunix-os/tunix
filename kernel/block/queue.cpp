#include <kernel/block.hpp>

namespace kernel::block {
Queue::Slot* Queue::get(Ticket ticket) {
    if (ticket.slot >= capacity || !ticket.generation)
        return nullptr;
    auto& slot = slots_[ticket.slot];
    return slot.generation == ticket.generation && slot.life.state() != Lifecycle::State::idle
               ? &slot
               : nullptr;
}

bool Queue::submit(const Request& request, Ticket& ticket) {
    if (stopped_ || !depth_ || depth_ > capacity || order_ == UINT64_MAX ||
        validate(geometry_, request) != Error::none)
        return false;
    const bool reserved = request.service == Service::writeback;
    const auto begin = reserved ? ordinary_capacity : 0;
    const auto end = reserved ? capacity : ordinary_capacity;
    for (unsigned i = begin; i < end; ++i) {
        auto& slot = slots_[i];
        if (slot.life.enqueue(slot.generation)) {
            slot.request = request;
            slot.order = ++order_;
            ticket = {i, slot.generation};
            return true;
        }
    }
    return false;
}

bool Queue::start(Ticket& ticket, Request& request, bool (*admit)(void*, Ticket), void* context) {
    if (stopped_)
        return false;
    unsigned selected = capacity, active = 0;
    for (unsigned i = 0; i < capacity; ++i) {
        const auto state = slots_[i].life.state();
        if (state == Lifecycle::State::quarantined)
            return false;
        if (state == Lifecycle::State::active) {
            if (slots_[i].request.operation == Operation::flush)
                return false;
            ++active;
        }
        if (state == Lifecycle::State::queued &&
            (selected == capacity || slots_[i].order < slots_[selected].order))
            selected = i;
    }
    if (selected == capacity || active >= depth_)
        return false;
    // Never bypass a queued flush, including when later requests have capacity.
    // Completed requests may retain buffers without blocking this barrier.
    if (active && slots_[selected].request.operation == Operation::flush)
        return false;
    auto& slot = slots_[selected];
    if (admit && !admit(context, {selected, slot.generation}))
        return false;
    if (!slot.life.publish(slot.generation))
        return false;
    ticket = {selected, slot.generation};
    request = slot.request;
    return true;
}

bool Queue::cancel(Ticket ticket) {
    auto* slot = get(ticket);
    return slot && slot->life.cancel(ticket.generation);
}

bool Queue::finish(Ticket ticket, Error error) {
    auto* slot = get(ticket);
    return slot && slot->life.finish(ticket.generation, error);
}

bool Queue::quarantine(Ticket ticket) {
    auto* slot = get(ticket);
    if (!slot || !slot->life.quarantine(ticket.generation))
        return false;
    // Reclamation proof cannot reopen an uncertain device. Recovery must create
    // a new adapter/queue only after independent reset and ownership validation.
    stopped_ = true;
    return true;
}

bool Queue::retire(Ticket ticket) {
    auto* slot = get(ticket);
    return slot && slot->life.retire(ticket.generation);
}

bool Queue::release(Ticket ticket) {
    auto* slot = get(ticket);
    return slot && slot->life.release(ticket.generation);
}

bool Queue::inspect(Ticket ticket, Lifecycle::State& state, Error& error) const {
    if (ticket.slot >= capacity || !ticket.generation)
        return false;
    const auto& slot = slots_[ticket.slot];
    if (slot.generation != ticket.generation || slot.life.state() == Lifecycle::State::idle)
        return false;
    state = slot.life.state();
    error = slot.life.result();
    return true;
}
}
