#include <kernel/block.hpp>

namespace kernel::block {
Queue::Slot* Queue::get(Ticket ticket) {
    if (!slots_ || ticket.slot >= count_ || !ticket.generation)
        return nullptr;
    auto& slot = slots_[ticket.slot];
    return slot.generation == ticket.generation && slot.life.state() != Lifecycle::State::idle
               ? &slot
               : nullptr;
}

bool Queue::grow(Slot* replacement, unsigned count) {
    if (!replacement || !slots_ || count <= count_ || count_ <= reserve)
        return false;
    if (replacement == slots_)
        return false;
    for (unsigned i = 0; i < count_; ++i) {
        auto& from = slots_[i];
        auto& to = replacement[i];
        from.life.relocate_to(to.life);
        to.request = from.request;
        to.generation = from.generation;
        to.previous = from.previous;
        to.next = from.next;
    }
    slots_ = replacement;
    count_ = count;
    return true;
}

bool Queue::submit(const Request& request, Ticket& ticket) {
    if (stopped_ || !slots_ || count_ <= reserve || !depth_ || depth_ > count_ ||
        validate(geometry_, request) != Error::none)
        return false;
    const bool reserved = request.service == Service::writeback;
    const unsigned credits = reserved ? reserve : ordinary_slots();
    unsigned index = recycled_[reserved];
    if (index != UINT32_MAX) {
        recycled_[reserved] = slots_[index].next;
    } else {
        if (fresh_[reserved] == credits)
            return false;
        index = fresh_[reserved]++;
        if (reserved)
            index += reserved_base_;
        else if (index >= reserved_base_)
            index += reserve;
    }
    auto& slot = slots_[index];
    if (!slot.life.enqueue(slot.generation))
        return false;
    slot.request = request;
    slot.previous = tail_;
    slot.next = UINT32_MAX;
    if (tail_ == UINT32_MAX)
        head_ = index;
    else
        slots_[tail_].next = index;
    tail_ = index;
    ticket = {index, slot.generation};
    return true;
}

void Queue::unlink(unsigned index) {
    const auto& slot = slots_[index];
    if (slot.previous == UINT32_MAX)
        head_ = slot.next;
    else
        slots_[slot.previous].next = slot.next;
    if (slot.next == UINT32_MAX)
        tail_ = slot.previous;
    else
        slots_[slot.next].previous = slot.previous;
}

bool Queue::start(Ticket& ticket, Request& request, bool (*admit)(void*, Ticket), void* context) {
    if (stopped_ || head_ == UINT32_MAX || active_ >= depth_ || flush_active_)
        return false;
    const auto index = head_;
    auto& slot = slots_[index];
    const bool flush = slot.request.operation == Operation::flush;
    if ((flush && active_) || (admit && !admit(context, {index, slot.generation})))
        return false;
    if (!slot.life.publish(slot.generation))
        return false;
    unlink(index);
    ++active_;
    flush_active_ = flush;
    ticket = {index, slot.generation};
    request = slot.request;
    return true;
}

bool Queue::cancel(Ticket ticket) {
    auto* slot = get(ticket);
    if (!slot || !slot->life.cancel(ticket.generation))
        return false;
    unlink(ticket.slot);
    return true;
}

bool Queue::finish(Ticket ticket, Error error) {
    auto* slot = get(ticket);
    if (!slot || !slot->life.finish(ticket.generation, error))
        return false;
    --active_;
    flush_active_ = false;
    return true;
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
    if (!slot || !slot->life.release(ticket.generation))
        return false;
    if (slot->generation != UINT64_MAX) {
        const bool reserved = this->reserved(ticket.slot);
        slot->next = recycled_[reserved];
        recycled_[reserved] = ticket.slot;
    }
    return true;
}

bool Queue::inspect(Ticket ticket, Lifecycle::State& state, Error& error) const {
    if (!slots_ || ticket.slot >= count_ || !ticket.generation)
        return false;
    const auto& slot = slots_[ticket.slot];
    if (slot.generation != ticket.generation || slot.life.state() == Lifecycle::State::idle)
        return false;
    state = slot.life.state();
    error = slot.life.result();
    return true;
}
}
