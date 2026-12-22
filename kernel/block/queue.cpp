// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
        to.finish = from.finish;
        to.tagged = from.tagged;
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
    slot.tagged = false;
    weighted_ += request.weight != 100;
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
    weighted_ -= slot.request.weight != 100;
    if (slot.previous == UINT32_MAX)
        head_ = slot.next;
    else
        slots_[slot.previous].next = slot.next;
    if (slot.next == UINT32_MAX)
        tail_ = slot.previous;
    else
        slots_[slot.next].previous = slot.previous;
    if (head_ == UINT32_MAX)
        virtual_time_ = 0;
}

// Give each request a persistent finish time in sectors divided by weight.
// Only the newly exposed suffix needs tags. A waiting request retains its
// place when a busier peer submits more work. The scan budget bounds IRQ-off
// work independently of the transport's dynamically growing ticket ledger.
unsigned Queue::select_weighted() {
    constexpr unsigned probes = InlineQueue::ordinary_capacity;
    const auto direction = slots_[head_].request.operation;
    unsigned selected = head_;
    uint64_t low = UINT64_MAX, high = 0;
    auto i = head_;
    for (unsigned n = 0; i != UINT32_MAX && n < probes; ++n, i = slots_[i].next) {
        auto& slot = slots_[i];
        const auto& r = slot.request;
        if (r.operation != direction || direction == Operation::flush || r.fua ||
            r.service != Service::ordinary)
            break;
        // Disjoint writes may pass each other. The enclosing interval is
        // deliberately conservative, including gaps between prior writes.
        if (direction == Operation::write) {
            auto end = r.lba + r.sectors; // Checked by validate() at submission.
            if (r.lba < high && low < end)
                break;
            low = r.lba < low ? r.lba : low;
            high = high < end ? end : high;
        }
        if (!slot.tagged) {
            auto start = virtual_time_;
            for (auto j = slot.previous; j != UINT32_MAX; j = slots_[j].previous) {
                const auto& prior = slots_[j];
                if (prior.request.workload == r.workload) {
                    if (int64_t(prior.finish - start) > 0)
                        start = prior.finish;
                    break;
                }
            }
            // At most probes * UINT32_MAX * 10000 ticks separate live
            // tags, so signed differences remain valid across wraparound.
            slot.finish = start + (uint64_t(r.sectors) * 10000 + r.weight - 1) / r.weight;
            slot.tagged = true;
        }
        if (int64_t(slot.finish - slots_[selected].finish) < 0)
            selected = i;
    }
    return selected;
}

bool Queue::start(Ticket& ticket, Request& request, bool (*admit)(void*, Ticket), void* context) {
    if (stopped_ || head_ == UINT32_MAX || active_ >= depth_ || flush_active_)
        return false;
    const bool flush = slots_[head_].request.operation == Operation::flush;
    if (flush && active_)
        return false;
    auto index = weighted_ && head_ != tail_ ? select_weighted() : head_;
    if (admit && !admit(context, {index, slots_[index].generation})) {
        if (index == head_ || !admit(context, {head_, slots_[head_].generation}))
            return false;
        index = head_;
    }
    auto& slot = slots_[index];
    if (!slot.life.publish(slot.generation))
        return false;
    if (slot.tagged && int64_t(slot.finish - virtual_time_) > 0)
        virtual_time_ = slot.finish;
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
