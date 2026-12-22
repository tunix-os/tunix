// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "state.hpp"

namespace service_reference {

Usage Budget::usage() const {
    return used_;
}

bool Budget::reserve(uint64_t bytes) {
    if (used_.requests == limit_.requests || bytes > limit_.bytes - used_.bytes ||
        limit_.responses - used_.responses < 2) {
        return false;
    }
    ++used_.requests;
    used_.bytes += bytes;
    used_.responses += 2;
    return true;
}

void Budget::release(uint64_t bytes) {
    --used_.requests;
    used_.bytes -= bytes;
    used_.responses -= 2;
}

Ledger::Ledger(Budget& budget, Identity identity, uint32_t slots, uint32_t slot_bytes)
    : budget_(budget), identity_(identity), slots_(slots), slot_bytes_(slot_bytes) {
    if (!identity.instance || !identity.connection || !slots || slots > max_slots || !slot_bytes ||
        slot_bytes > max_slot_bytes) {
        slots_ = 0;
        closed_ = true;
    }
}

Result Ledger::prepare(const Record& r) {
    if (closed_) {
        return Result::closed;
    }
    if (!valid_record(r) || r.kind != Kind::submit || r.identity.instance != identity_.instance ||
        r.identity.connection != identity_.connection || r.key.slot >= slots_ ||
        r.input_size > slot_bytes_ || r.output_size > slot_bytes_ || r.key.request <= high_water_) {
        return Result::protocol_error;
    }
    Entry& e = entries_[r.key.slot];
    if (e.generation != r.key.generation || e.phase == Phase::exhausted) {
        return Result::protocol_error;
    }
    // Even a valid overload rejection consumes the SUBMIT identity.
    high_water_ = r.key.request;
    if (e.phase != Phase::free) {
        // Reusing an owned slot is a protocol error, not a reclaimable rejection.
        return Result::protocol_error;
    }
    const uint64_t charge = uint64_t(r.input_size) + r.output_size + 2 * wire_size + sizeof(Entry);
    if (!budget_.reserve(charge)) {
        return Result::rejected;
    }
    e.submission = r;
    e.charge = charge;
    e.phase = Phase::preparing;
    return Result::ok;
}

Result Ledger::find(Key key, Entry*& e) {
    e = nullptr;
    if (!key.request || !key.generation || key.slot >= slots_ || key.request > high_water_) {
        return Result::protocol_error;
    }
    // An old ID naming a different live slot must not be treated as retired.
    for (uint32_t i = 0; i < slots_; ++i) {
        Entry& candidate = entries_[i];
        if (candidate.phase != Phase::free && candidate.phase != Phase::exhausted &&
            candidate.submission.key.request == key.request) {
            if (i != key.slot || candidate.generation != key.generation) {
                return Result::protocol_error;
            }
            e = &candidate;
            return Result::ok;
        }
    }
    // No tombstone allocation. Past IDs without a live entry cannot change credit.
    return Result::ignored;
}

void Ledger::retire(Entry& e, bool advance) {
    budget_.release(e.charge);
    uint64_t generation = e.generation;
    const bool available = !advance || next_generation(generation, generation);
    e = Entry{};
    e.generation = generation;
    e.phase = available ? Phase::free : Phase::exhausted;
    if (!available) {
        closed_ = true;
    }
}

Result Ledger::reject_preparation(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (e->phase != Phase::preparing) {
        return Result::wrong_state;
    }
    retire(*e, false);
    return Result::ok;
}

Result Ledger::accept(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (closed_) {
        return Result::closed;
    }
    if (e->phase != Phase::preparing) {
        return Result::wrong_state;
    }
    e->phase = Phase::queued;
    return Result::ok;
}

void Ledger::terminal(Entry& e, Outcome outcome, uint32_t output_size) {
    e.outcome = outcome;
    e.output_size = output_size;
    e.phase = Phase::terminal;
}

Result Ledger::claim(Key key, uint64_t monotonic_now) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (closed_) {
        return Result::closed;
    }
    if (e->phase != Phase::queued) {
        return Result::wrong_state;
    }
    if ((e->submission.flags & deadline_flag) && monotonic_now >= e->submission.start_deadline) {
        terminal(*e, Outcome::expired, 0);
        return Result::ignored;
    }
    e->phase = Phase::executing;
    return Result::ok;
}

Result Ledger::requeue_unstarted(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok)
        return found;
    if (closed_ || e->phase != Phase::executing)
        return Result::wrong_state;
    e->phase = Phase::queued;
    return Result::ok;
}

Result Ledger::cancel(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (e->phase == Phase::preparing) {
        return Result::wrong_state;
    }
    if (e->phase != Phase::queued) {
        return Result::ignored;
    }
    terminal(*e, Outcome::cancelled, 0);
    return Result::ok;
}

Result Ledger::finish(Key key, Outcome outcome, uint32_t output_size) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (e->phase != Phase::executing || (outcome != Outcome::done && outcome != Outcome::failed) ||
        output_size > e->submission.output_size) {
        return Result::wrong_state;
    }
    terminal(*e, outcome, output_size);
    return Result::ok;
}

Result Ledger::acknowledge(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (closed_) {
        return Result::closed;
    }
    if (e->phase == Phase::preparing || e->acknowledged) {
        return Result::wrong_state;
    }
    e->acknowledged = true;
    return Result::ok;
}

Result Ledger::deliver(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (closed_) {
        return Result::closed;
    }
    if (e->phase != Phase::terminal || !e->acknowledged) {
        return Result::wrong_state;
    }
    e->phase = Phase::delivered;
    return Result::ok;
}

Result Ledger::release(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (e->phase != Phase::delivered) {
        return Result::wrong_state;
    }
    retire(*e, true);
    return Result::ok;
}

void Ledger::disconnect() {
    closed_ = true;
}

Result Ledger::discard(Key key) {
    Entry* e;
    const Result found = find(key, e);
    if (found != Result::ok) {
        return found;
    }
    if (!closed_ || e->phase == Phase::executing) {
        return Result::wrong_state;
    }
    retire(*e, e->phase != Phase::preparing);
    return Result::ok;
}

const Entry* Ledger::entry(uint32_t slot) const {
    return slot < slots_ ? &entries_[slot] : nullptr;
}

uint64_t Ledger::high_water() const {
    return high_water_;
}

bool Ledger::closed() const {
    return closed_;
}

}
