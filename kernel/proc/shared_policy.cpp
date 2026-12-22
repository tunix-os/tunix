// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/shared_policy.hpp>

namespace kernel::sched {
namespace {
void invariant(bool ok) {
    if (!ok)
        __builtin_trap();
}

uint64_t ceil_div(unsigned __int128 value, uint64_t divisor) {
    const auto high = uint64_t(value >> 64), low = uint64_t(value);
    if (!divisor || high >= divisor)
        return UINT64_MAX;
    uint64_t quotient, remainder;
    asm("divq %[divisor]"
        : "=a"(quotient), "=d"(remainder)
        : "a"(low), "d"(high), [divisor] "r"(divisor)
        : "cc");
    return quotient == UINT64_MAX ? quotient : quotient + (remainder != 0);
}
}

bool SharedTask::initialize(uint64_t identity, uint32_t weight, uint64_t request, unsigned cpus) {
    if (owner_ || !identity || !weight || weight > 65536 || !request || request > 1000000000 ||
        !cpus || !allowed_.configure(cpus))
        return false;
    identity_ = identity;
    weight_ = weight;
    request_ = remaining_ = request;
    lag_ = 0;
    rate_ = protection_ = 0;
    cpu_ = UINT32_MAX;
    state_ = SharedState::detached;
    return true;
}

bool SharedPolicy::Layout::prepare(unsigned cpus) {
    if (!cpus || count)
        return false;
    const unsigned words = 1 + (cpus - 1) / 64;
    if ((cpus > 1 && (!slots.allocate(cpus) || !search.allocate(cpus))) ||
        (words > 1 && !mask.allocate(words)))
        return false;
    auto* bits = mask.size ? mask.data : &inline_mask;
    for (unsigned i = 0; i < words; ++i) {
        const auto left = cpus - i * 64;
        bits[i] = left < 64 ? (uint64_t(1) << left) - 1 : UINT64_MAX;
    }
    count = cpus;
    return true;
}

bool SharedPolicy::configure(Layout&& next) {
    auto* workspace = allocator_.workspace();
    if (owned_ || !next.count ||
        (next.count > 1 &&
         (!workspace || next.count > workspace->processors.size ||
          workspace->masks.size / (1 + (next.count - 1) / 64) < workspace->members.size)))
        return false;
    layout_ = static_cast<Layout&&>(next);
    search_id_ = 0;
    return true;
}

bool SharedPolicy::accepts(const SharedTask& t, Mask allowed) const {
    if (!cpus() || !allowed.bits || allowed.words != words() || t.allowed_.words() < words())
        return false;
    bool any = false;
    for (unsigned w = 0; w < words(); ++w) {
        if (allowed.bits[w] & ~domain_mask()[w])
            return false;
        any |= allowed.bits[w] != 0;
    }
    return any;
}

void SharedPolicy::notify_running(uint64_t bits, unsigned word) {
    for (; bits; bits &= bits - 1) {
        auto& entry = slot(word * 64 + __builtin_ctzll(bits));
        entry.notify |= entry.running != nullptr;
    }
}

bool SharedPolicy::update_allowed(SharedTask& t, Mask allowed) {
    bool changed = false;
    for (unsigned w = 0; w < words(); ++w) {
        const auto old = t.allowed_.load(w), next = allowed.bits[w];
        if (old != next) {
            t.allowed_.store(w, next);
            changed = true;
            if (active(t))
                notify_running(old | next, w);
        }
    }
    return changed;
}

bool SharedPolicy::active(const SharedTask& t) {
    return t.state_ != SharedState::sleeping;
}

bool SharedPolicy::advance(uint64_t now) {
    if (now < observed_)
        return false;
    const auto elapsed = now - observed_;
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        const auto lag = t->lag_ + __int128(elapsed) * t->rate_ -
                         (t->state_ == SharedState::running ? __int128(elapsed) * scale : 0);
        if (lag < -lag_limit || lag > lag_limit)
            return false;
    }
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        t->lag_ += __int128(elapsed) * t->rate_;
        if (t->state_ == SharedState::running) {
            t->lag_ -= __int128(elapsed) * scale;
            if (elapsed >= t->remaining_)
                t->remaining_ = t->request_ - (elapsed - t->remaining_) % t->request_;
            else
                t->remaining_ -= elapsed;
            t->protection_ = elapsed < t->protection_ ? t->protection_ - elapsed : 0;
        }
    }
    observed_ = now;
    return true;
}

void SharedPolicy::refresh() {
    auto* scratch = allocator_.workspace();
    const bool singleton = cpus() == 1;
    uint64_t total_weight = 0;
    active_ = 0;
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        if (singleton)
            total_weight += t->weight_;
        else {
            scratch->weights[active_] = t->weight_;
            for (unsigned w = 0; w < words(); ++w)
                scratch->masks[size_t(active_) * words() + w] = t->allowed_[w];
        }
        ++active_;
    }
    if (!singleton)
        invariant(allocator_.solve(scratch->weights.data, scratch->masks.data, active_,
                                   domain_mask(), words(), scratch->rates.data));
    unsigned i = 0;
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        const auto rate = singleton ? scale * t->weight_ / total_weight : scratch->rates[i];
        if (rate != t->rate_)
            for (unsigned w = 0; w < words(); ++w)
                notify_running(t->allowed_[w], w);
        t->rate_ = rate;
        ++i;
    }
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    ++rebuilds_;
#endif
}

bool SharedPolicy::before(const SharedTask& a, const SharedTask& b) {
    const bool eligible_a = a.lag_ >= 0, eligible_b = b.lag_ >= 0;
    if (eligible_a != eligible_b)
        return eligible_a;
    if (!eligible_a) {
        const auto lhs = -a.lag_ * b.rate_, rhs = -b.lag_ * a.rate_;
        if (lhs != rhs)
            return lhs < rhs;
    }
    return deadline_before(a, b);
}

bool SharedPolicy::deadline_before(const SharedTask& a, const SharedTask& b) {
    const auto lhs = (__int128(a.remaining_) * scale - a.lag_) * b.rate_;
    const auto rhs = (__int128(b.remaining_) * scale - b.lag_) * a.rate_;
    return lhs != rhs ? lhs < rhs : a.identity_ < b.identity_;
}

bool SharedPolicy::claim(SharedTask* task) {
    // Breadth-first augmenting paths preserve previous placements if a free
    // allowed CPU exists. The preallocated queue visits a slot at most once.
    if (++search_id_ == 0) {
        for (unsigned cpu = 0; cpu < cpus(); ++cpu)
            slot(cpu).seen = 0;
        ++search_id_;
    }
    auto& search = layout_.search;
    unsigned head = 0, tail = 0;
    auto expand = [&](SharedTask* candidate, unsigned parent) {
        auto push = [&](unsigned cpu) {
            auto& entry = slot(cpu);
            if (!entry.fixed && entry.seen != search_id_) {
                entry.seen = search_id_;
                entry.parent = parent;
                search[tail++] = cpu;
            }
        };
        const auto preferred = candidate->cpu_;
        if (preferred < cpus() && candidate->allowed_.contains(preferred))
            push(preferred);
        for (unsigned w = 0; w < words(); ++w)
            for (auto bits = candidate->allowed_[w]; bits; bits &= bits - 1)
                push(w * 64 + __builtin_ctzll(bits));
    };

    expand(task, UINT32_MAX);
    while (head < tail) {
        auto cpu = search[head++];
        if (auto* displaced = slot(cpu).selected) {
            expand(displaced, cpu);
            continue;
        }
        while (slot(cpu).parent != UINT32_MAX) {
            const auto parent = slot(cpu).parent;
            slot(cpu).selected = slot(parent).selected;
            cpu = parent;
        }
        slot(cpu).selected = task;
        return true;
    }
    return false;
}

void SharedPolicy::plan() {
    for (auto* t = first_; t; t = t->next_)
        t->committed_ = false;
    selected_count_ = 0;
    for (unsigned cpu = 0; cpu < cpus(); ++cpu) {
        auto& entry = slot(cpu);
        entry.previous = entry.selected;
        entry.selected = nullptr;
        entry.fixed = false;
        auto* t = entry.running;
        auto* pending = entry.dispatch;
        // An observed handoff owns the slot until begin() or invalidation.
        // A protected runner retains it while its affinity still admits it.
        if (pending && pending->owner_ == this && pending->state_ == SharedState::ready &&
            pending->allowed_.contains(cpu)) {
            entry.selected = pending;
            pending->committed_ = true;
        } else {
            entry.dispatch = nullptr;
            if (t && t->protection_ && t->allowed_.contains(cpu))
                entry.selected = t;
        }
        if (entry.selected) {
            entry.fixed = true;
            ++selected_count_;
        }
    }
    const bool singleton = cpus() == 1;
    SharedTask* best = nullptr;
    auto* order = singleton ? nullptr : allocator_.workspace()->order.data;
    unsigned count = 0;
    for (auto* t = first_; t; t = t->next_) {
        if ((t->state_ != SharedState::ready && t->state_ != SharedState::running) ||
            t->committed_ || (t->state_ == SharedState::running && slot(t->cpu_).fixed))
            continue;
        if (singleton) {
            if (!slot(0).fixed && (!best || before(*t, *best)))
                best = t;
        } else
            order[count++] = t;
    }
    if (best) {
        slot(0).selected = best;
        ++selected_count_;
    }
    // In-place heap sort avoids quadratic comparisons at full
    // admission. Deadlines/rates can change together, so this is rebuilt from
    // the coherent observation rather than retaining stale ordering keys.
    const auto sift = [&](unsigned root, unsigned size) {
        auto* value = order[root];
        while (root * 2 + 1 < size) {
            unsigned child = root * 2 + 1;
            if (child + 1 < size && before(*order[child], *order[child + 1]))
                ++child;
            if (!before(*value, *order[child]))
                break;
            order[root] = order[child];
            root = child;
        }
        order[root] = value;
    };
    for (unsigned i = count / 2; i; --i)
        sift(i - 1, count);
    for (unsigned size = count; size > 1; --size) {
        auto* last = order[size - 1];
        order[size - 1] = order[0];
        order[0] = last;
        sift(0, size - 1);
    }
    for (unsigned i = 0; i < count && selected_count_ < cpus(); ++i)
        selected_count_ += claim(order[i]);
    for (unsigned cpu = 0; cpu < cpus(); ++cpu) {
        auto& entry = slot(cpu);
        entry.notify |= entry.selected != entry.previous && entry.selected != entry.running;
    }
}

bool SharedPolicy::admit(SharedTask& t, uint64_t now, Mask allowed) {
    if (t.owner_ || !t.identity_ || !accepts(t, allowed))
        return false;
    if (cpus() > 1 && (!allocator_.workspace() || owned_ >= allocator_.workspace()->members.size))
        return false;
    for (auto* member = first_; member; member = member->next_)
        if (member->identity_ == t.identity_)
            return false;
    if (!advance(now))
        return false;
    t.next_ = first_;
    if (first_)
        first_->previous_ = &t;
    first_ = &t;
    t.owner_ = this;
    t.state_ = SharedState::ready;
    update_allowed(t, allowed);
    ++owned_;
    refresh();
    plan();
    return true;
}

bool SharedPolicy::publish(SharedTask& t, uint64_t now, Mask allowed) {
    if (t.owner_ != this ||
        (t.state_ != SharedState::pending && t.state_ != SharedState::sleeping) ||
        !accepts(t, allowed) || !advance(now))
        return false;
    const bool was_sleeping = t.state_ == SharedState::sleeping;
    t.state_ = SharedState::ready;
    if (update_allowed(t, allowed) || was_sleeping)
        refresh();
    plan();
    return true;
}

void SharedPolicy::remove(SharedTask& t) {
    if (t.previous_)
        t.previous_->next_ = t.next_;
    else
        first_ = t.next_;
    if (t.next_)
        t.next_->previous_ = t.previous_;
    t.previous_ = t.next_ = nullptr;
    t.owner_ = nullptr;
    t.state_ = SharedState::detached;
    t.rate_ = 0;
    t.protection_ = 0;
    t.cpu_ = UINT32_MAX;
    for (size_t w = 0; w < t.allowed_.words(); ++w)
        t.allowed_.store(w, 0);
    --owned_;
}

bool SharedPolicy::extract(SharedTask& t, uint64_t now) {
    if (t.owner_ != this || t.state_ == SharedState::running || !advance(now))
        return false;
    const bool was_active = active(t);
    remove(t);
    if (was_active)
        refresh();
    plan();
    return true;
}

bool SharedPolicy::affinity(SharedTask& t, uint64_t now, Mask allowed) {
    if (t.owner_ != this || !accepts(t, allowed) || !advance(now))
        return false;
    if (update_allowed(t, allowed) && active(t))
        refresh();
    plan();
    return true;
}

bool SharedPolicy::reweight(SharedTask& t, uint64_t now, uint32_t weight) {
    if (t.owner_ != this || !weight || weight > 65536 || !advance(now))
        return false;
    t.weight_ = weight;
    if (active(t))
        refresh();
    plan();
    return true;
}

bool SharedPolicy::request_length(SharedTask& t, uint64_t now, uint64_t request) {
    if (t.owner_ != this || !request || request > 1000000000 || !advance(now))
        return false;
    t.request_ = request;
    plan();
    return true;
}

bool SharedPolicy::begin(unsigned cpu, uint64_t now, uint64_t protection, SharedTask*& out) {
    if (cpu >= cpus() || slot(cpu).running || protection > 1000000000 || !advance(now))
        return false;
    plan();
    out = slot(cpu).selected;
    if (!out || out->state_ != SharedState::ready) {
        out = nullptr; // A requested remote handoff has not yet released its slot.
        return true;
    }
    out->state_ = SharedState::running;
    out->cpu_ = cpu;
    out->protection_ = protection < out->remaining_ ? protection : out->remaining_;
    slot(cpu).running = out;
    plan();
    return true;
}

bool SharedPolicy::stop(unsigned cpu, uint64_t now, SharedStop disposition) {
    if (cpu >= cpus() || !slot(cpu).running ||
        (disposition != SharedStop::ready && disposition != SharedStop::blocked &&
         disposition != SharedStop::retired) ||
        !advance(now))
        return false;
    auto& t = *slot(cpu).running;
    slot(cpu).running = nullptr;
    t.protection_ = 0;
    if (disposition == SharedStop::retired) {
        remove(t);
        refresh();
    } else if (disposition == SharedStop::blocked) {
        t.state_ = SharedState::sleeping;
        if (t.lag_ > 0)
            t.lag_ = 0;
        t.rate_ = 0;
        refresh();
    } else {
        t.state_ = SharedState::pending;
    }
    plan();
    return true;
}

bool SharedPolicy::observe(unsigned cpu, uint64_t now, SharedDecision& out, uint64_t event_floor) {
    if (cpu >= cpus() || !advance(now))
        return false;
    plan();
    SharedDecision next;
    auto* current = slot(cpu).running;
    if (current && current != slot(cpu).selected) {
        if (slot(cpu).selected && slot(cpu).selected->state_ == SharedState::ready)
            slot(cpu).dispatch = slot(cpu).selected;
        next.preempt = true;
        next.after_ns = 0;
    } else if (current && selected_count_ < active_) {
        next.after_ns = current->remaining_;
        for (auto* t = first_; t; t = t->next_) {
            if (t->state_ == SharedState::ready && t->allowed_.contains(cpu) &&
                deadline_before(*t, *current)) {
                auto crossing =
                    t->lag_ < 0 ? ceil_div(static_cast<unsigned __int128>(-t->lag_), t->rate_) : 0;
                if (crossing && crossing < event_floor)
                    crossing = event_floor;
                if (crossing < current->protection_)
                    crossing = current->protection_;
                // Matching may assign this candidate to another CPU. Avoid a
                // zero-delay event while that CPU acknowledges its handoff.
                if (!crossing)
                    crossing = event_floor;
                if (crossing < next.after_ns)
                    next.after_ns = crossing;
            }
        }
    }
    out = next;
    return true;
}

bool SharedPolicy::take_notification(unsigned cpu) {
    if (cpu >= cpus())
        return false;
    auto& entry = slot(cpu);
    const bool notify = entry.notify;
    entry.notify = false;
    return notify;
}

bool SharedPolicy::claimable(unsigned cpu) const {
    return cpu < cpus() && !slot(cpu).running && slot(cpu).selected &&
           slot(cpu).selected->state_ == SharedState::ready;
}
}
