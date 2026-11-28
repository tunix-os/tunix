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

bool SharedTask::initialize(uint64_t identity, uint32_t weight, uint64_t request) {
    if (owner_ || !identity || !weight || weight > 65536 || !request || request > 1000000000)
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

bool SharedPolicy::configure(uint64_t cpus) {
    if (owned_ || !cpus || ((cpus & (cpus - 1)) &&
        (!allocator_.workspace() || unsigned(__builtin_popcountll(cpus)) > allocator_.workspace()->processors.size)))
        return false;
    cpus_ = cpus;
    return true;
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
    const bool singleton = !(cpus_ & (cpus_ - 1));
    uint64_t total_weight = 0;
    active_ = 0;
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        if (singleton)
            total_weight += t->weight_;
        else {
            scratch->weights[active_] = t->weight_;
            scratch->masks[active_] = t->allowed_;
        }
        ++active_;
    }
    if (!singleton)
        invariant(allocator_.solve(scratch->weights.data, scratch->masks.data,
                                   active_, cpus_, scratch->rates.data));
    uint64_t affected = 0;
    unsigned i = 0;
    for (auto* t = first_; t; t = t->next_) {
        if (!active(*t))
            continue;
        const auto rate = singleton ? scale * t->weight_ / total_weight : scratch->rates[i];
        if (rate != t->rate_)
            affected |= t->allowed_;
        t->rate_ = rate;
        ++i;
    }
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    ++rebuilds_;
#endif
    // Rate/membership changes can require a timer even when the selected task
    // is unchanged. Affected occupied slots must reevaluate their local event timers.
    for (auto bits = affected; bits; bits &= bits - 1) {
        const unsigned cpu = __builtin_ctzll(bits);
        if (running_[cpu])
            notify_ |= 1ull << cpu;
    }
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

bool SharedPolicy::claim(SharedTask* t, uint64_t& seen, uint64_t fixed) {
    auto allowed = t->allowed_ & ~seen & ~fixed;
    const auto preferred = t->cpu_ < max_cpus ? 1ull << t->cpu_ : 0;
    // Preserve higher-priority placements when a free slot can accommodate
    // this task. Augment only when restrictions actually require displacement.
    auto empty = allowed;
    while (empty) {
        const auto bit = (empty & preferred) ? preferred : empty & -empty;
        empty &= ~bit;
        const auto cpu = unsigned(__builtin_ctzll(bit));
        if (!selected_[cpu]) {
            selected_[cpu] = t;
            seen |= bit;
            return true;
        }
    }
    while (allowed) {
        const auto bit = (allowed & preferred) ? preferred : allowed & -allowed;
        const auto cpu = unsigned(__builtin_ctzll(bit));
        allowed &= ~bit;
        if (seen & bit)
            continue;
        seen |= bit;
        if (!selected_[cpu] || claim(selected_[cpu], seen, fixed)) {
            selected_[cpu] = t;
            return true;
        }
    }
    return false;
}

void SharedPolicy::plan() {
    SharedTask* previous[max_cpus];
    uint64_t fixed = 0;
    for (auto* t = first_; t; t = t->next_)
        t->committed_ = false;
    selected_count_ = 0;
    for (auto bits = cpus_; bits; bits &= bits - 1) {
        const unsigned cpu = __builtin_ctzll(bits);
        previous[cpu] = selected_[cpu];
        auto* t = running_[cpu];
        selected_[cpu] = nullptr;
        auto* pending = dispatch_[cpu];
        // A ready task selected by observe() owns a dispatch commitment.
        // Replanning must not keep moving it ahead of an occupied CPU while
        // that CPU acknowledges the handoff. Membership and affinity changes
        // may cancel the commitment; begin() consumes it under this same lock.
        if (pending && pending->owner_ == this && pending->state_ == SharedState::ready &&
            (pending->allowed_ & (1ull << cpu))) {
            selected_[cpu] = pending;
            pending->committed_ = true;
            fixed |= 1ull << cpu;
            ++selected_count_;
        } else {
            dispatch_[cpu] = nullptr;
            if (t && t->protection_ && (t->allowed_ & (1ull << cpu))) {
                selected_[cpu] = t;
                fixed |= 1ull << cpu;
                ++selected_count_;
            }
        }
    }
    const bool singleton = !(cpus_ & (cpus_ - 1));
    SharedTask* best = nullptr;
    auto* order = singleton ? nullptr : allocator_.workspace()->order.data;
    unsigned count = 0;
    for (auto* t = first_; t; t = t->next_) {
        if ((t->state_ != SharedState::ready && t->state_ != SharedState::running) ||
            t->committed_ ||
            (t->state_ == SharedState::running && (fixed & (1ull << t->cpu_))))
            continue;
        if (singleton) {
            if (!fixed && (!best || before(*t, *best)))
                best = t;
        } else
            order[count++] = t;
    }
    if (best) {
        selected_[__builtin_ctzll(cpus_)] = best;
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
    for (unsigned i = 0; i < count; ++i) {
        uint64_t seen = 0;
        selected_count_ += claim(order[i], seen, fixed);
    }
    for (auto bits = cpus_; bits; bits &= bits - 1) {
        const unsigned cpu = __builtin_ctzll(bits);
        if (selected_[cpu] != previous[cpu] && selected_[cpu] != running_[cpu])
            notify_ |= 1ull << cpu;
    }
}

bool SharedPolicy::admit(SharedTask& t, uint64_t now, uint64_t allowed) {
    if (t.owner_ || !t.identity_ || !allowed || (allowed & ~cpus_))
        return false;
    if ((cpus_ & (cpus_ - 1)) &&
        (!allocator_.workspace() || owned_ >= allocator_.workspace()->members.size))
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
    t.allowed_ = allowed;
    t.state_ = SharedState::ready;
    ++owned_;
    refresh();
    plan();
    return true;
}

bool SharedPolicy::publish(SharedTask& t, uint64_t now, uint64_t allowed) {
    if (t.owner_ != this ||
        (t.state_ != SharedState::pending && t.state_ != SharedState::sleeping) || !allowed ||
        (allowed & ~cpus_) || !advance(now))
        return false;
    const bool changed = t.state_ == SharedState::sleeping || t.allowed_ != allowed;
    t.state_ = SharedState::ready;
    t.allowed_ = allowed;
    if (changed)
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

bool SharedPolicy::affinity(SharedTask& t, uint64_t now, uint64_t allowed) {
    if (t.owner_ != this || !allowed || (allowed & ~cpus_) || !advance(now))
        return false;
    if (t.allowed_ != allowed) {
        const auto affected = t.allowed_ | allowed;
        t.allowed_ = allowed;
        if (active(t)) {
            refresh();
            // Eligibility can move to another protected CPU without changing
            // any fluid rate. That CPU still needs its event timer refreshed.
            for (auto bits = affected; bits; bits &= bits - 1) {
                const unsigned cpu = __builtin_ctzll(bits);
                if (running_[cpu])
                    notify_ |= 1ull << cpu;
            }
        }
    }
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
    if (cpu >= max_cpus || !(cpus_ & (1ull << cpu)) || running_[cpu] || protection > 1000000000 ||
        !advance(now))
        return false;
    plan();
    out = selected_[cpu];
    if (!out || out->state_ != SharedState::ready) {
        out = nullptr; // A requested remote handoff has not yet released its slot.
        return true;
    }
    out->state_ = SharedState::running;
    out->cpu_ = cpu;
    out->protection_ = protection < out->remaining_ ? protection : out->remaining_;
    running_[cpu] = out;
    plan();
    return true;
}

bool SharedPolicy::stop(unsigned cpu, uint64_t now, SharedStop disposition) {
    if (cpu >= max_cpus || !running_[cpu] ||
        (disposition != SharedStop::ready && disposition != SharedStop::blocked &&
         disposition != SharedStop::retired) ||
        !advance(now))
        return false;
    auto& t = *running_[cpu];
    running_[cpu] = nullptr;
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
    if (cpu >= max_cpus || !advance(now))
        return false;
    plan();
    SharedDecision next;
    auto* current = running_[cpu];
    if (current && current != selected_[cpu]) {
        if (selected_[cpu] && selected_[cpu]->state_ == SharedState::ready)
            dispatch_[cpu] = selected_[cpu];
        next.preempt = true;
        next.after_ns = 0;
    } else if (current && selected_count_ < active_) {
        next.after_ns = current->remaining_;
        for (auto* t = first_; t; t = t->next_) {
            if (t->state_ == SharedState::ready && (t->allowed_ & (1ull << cpu)) &&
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

uint64_t SharedPolicy::notifications() {
    const auto result = notify_;
    notify_ = 0;
    return result;
}

bool SharedPolicy::claimable(unsigned cpu) const {
    return cpu < max_cpus && !running_[cpu] && selected_[cpu] &&
           selected_[cpu]->state_ == SharedState::ready;
}
}
