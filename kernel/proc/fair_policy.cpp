// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_policy.hpp>

namespace kernel::sched {
namespace {
// Failure here means corrupted internal membership, not a recoverable request.
// Freestanding and host tests both fail closed without introducing callbacks.
void invariant(bool valid) {
    if (!valid)
        __builtin_trap();
}

bool earlier(const FairNode& a, const FairNode& b) {
    return a.deadline_value() < b.deadline_value() ||
           (a.deadline_value() == b.deadline_value() && a.tie_before(b));
}
}

bool FairTask::initialize(uint64_t identity, uint32_t weight, uint64_t request_ns) {
    if (owner_ || !identity || !account_.initialize(weight, request_ns))
        return false;
    burst_ns_ = 0;
    short_burst_ = false;
    latency_ = TU_LATENCY_AUTO;
    blocked_at_ = 0;
    blocked_burst_ns_ = 0;
    node_.identity = identity;
    return true;
}

bool FairTask::detached_weight(uint32_t weight) {
    if (owner_)
        return false;
    FairAccount temporary;
    if (!temporary.attach(account_))
        return false;
    const bool result = temporary.reweight(account_, weight);
    invariant(temporary.remove(account_));
    return result;
}

FairTask* FairPolicy::task(FairNode* node) {
    return node ? static_cast<FairTask::Node*>(node)->task : nullptr;
}

void FairPolicy::sync(FairTask& t) {
    invariant(!t.node_.queued());
    t.node_.runtime = t.account_.runtime();
    t.node_.deadline = t.state_ == FairState::delayed ? t.node_.runtime : t.account_.deadline();
}

void FairPolicy::index(FairTask& t) {
    sync(t);
    if (t.state_ == FairState::ready)
        invariant(ready_.insert(t.node_));
}

void FairPolicy::unindex(FairTask& t) {
#if TUNIX_KEY_LATENCY_PROFILE
    if (traced_wake_ == &t)
        traced_wake_ = nullptr;
#endif
    if (expedited_ == &t)
        expedited_ = nullptr;
    if (t.state_ == FairState::ready)
        invariant(ready_.remove(t.node_));
}

bool FairPolicy::rebase() {
    int64_t offset;
    if (!account_.rebase(offset))
        return false;
    // Ledger admission bounds guarantee these translations fit int64_t.
    invariant(ready_.translate(offset));
    if (current_)
        sync(*current_);
    return true;
}

void FairPolicy::normalize(FairTask& t) {
    if (t.state_ == FairState::delayed && !t.account_.attached()) {
        invariant(account_.remove(t.account_));
        t.state_ = FairState::sleeping;
    }
}

void FairPolicy::prune() {
    account_.prune();
}

bool FairPolicy::advance(uint64_t now) {
    if (clock_started_ && now < observed_)
        return false;
    if (current_ && now != observed_) {
        const auto elapsed = now - observed_;
        constexpr auto long_burst = short_burst_ns;
        const auto left = long_burst - current_->burst_ns_;
        const auto burst = current_->burst_ns_ + (elapsed < left ? uint32_t(elapsed) : left);
        // Only the next request changes. Preemptions and yields do not create a new burst.
        if (renewal_length_ && elapsed >= current_->account_.remaining()) {
            const auto request =
                renewal_length_(current_->short_burst_ && burst < long_burst, current_->latency_);
            invariant(account_.request_length(current_->account_, request));
        }
        if (!account_.charge(current_->account_, elapsed)) {
            if (!rebase() || !account_.charge(current_->account_, elapsed))
                return false;
        }
        current_->burst_ns_ = burst;
        protection_left_ = elapsed < protection_left_ ? protection_left_ - elapsed : 0;
        sync(*current_);
    }
    observed_ = now;
    clock_started_ = true;
    prune();
    return true;
}

bool FairPolicy::attach(FairTask& t, int64_t lag) {
    if (account_.attach(t.account_, lag))
        return true;
    return rebase() && account_.attach(t.account_, lag);
}

bool FairPolicy::admit(FairTask& t, uint64_t now, int64_t lag) {
    if (t.owner_ || !t.identity() || !t.account_.weight() || owned_ == FairAccount::maximum_members)
        return false;
    if (!advance(now) || !attach(t, lag))
        return false;
    t.owner_ = this;
    t.state_ = FairState::ready;
    ++owned_;
    index(t);
    prune();
    return true;
}

bool FairPolicy::wake(FairTask& t, uint64_t now) {
    if (t.owner_ != this || (t.state_ != FairState::sleeping && t.state_ != FairState::delayed))
        return false;
    if (!advance(now))
        return false;
    normalize(t);
    if (t.state_ == FairState::sleeping) {
        if (!attach(t, 0))
            return false;
    } else {
        invariant(account_.undelay(t.account_));
    }
    // A real off-stack sleep must at least match its preceding CPU burst.
    // Yield and a wake racing park never pass through this classification.
    t.short_burst_ = t.blocked_burst_ns_ != 0 && t.blocked_burst_ns_ < short_burst_ns &&
                     now > t.blocked_at_ && now - t.blocked_at_ >= t.blocked_burst_ns_;
    t.state_ = FairState::ready;
    index(t);
    prune();
    return true;
}

bool FairPolicy::expedite(FairTask& task, WakeTicket ticket) {
    if (task.owner_ != this || task.state_ != FairState::ready || !ticket.live(observed_))
        return false;
    // Competing sources share one bounded reservation per CPU. A new
    // notification can neither extend nor replace an admitted dispatch.
    if (observed_ < next_expedite_ || (expedited_ && expedite_ticket_.live(observed_)))
        return false;
    expedited_ = &task;
    expedite_ticket_ = ticket;
    return true;
}

#if TUNIX_KEY_LATENCY_PROFILE
void FairPolicy::trace_wake(FairTask& task) {
    task.wake_decision_ns = 0;
    traced_wake_ = &task;
}

void FairPolicy::trace_decision(uint64_t now, WakeDecision reason) {
    if (traced_wake_) {
        traced_wake_->wake_decision_ns = now;
        traced_wake_->wake_decision = reason;
        traced_wake_ = nullptr;
    }
}

void FairPolicy::trace_realtime(uint64_t now) {
    trace_decision(now, WakeDecision::realtime);
}
#endif

FairTask* FairPolicy::expedited(uint64_t now) {
    if (expedited_ && !expedite_ticket_.live(now))
        expedited_ = nullptr;
    return expedited_ && account_.eligible(expedited_->account_) ? expedited_ : nullptr;
}

bool FairPolicy::begin(uint64_t now, FairTask*& out, uint64_t protection_ns) {
    if (current_ || protection_ns > FairAccount::maximum_request || !advance(now))
        return false;
    auto* t = expedited(now);
    if (t) {
        protection_ns = expedited_dispatch_ns;
        // Spend this CPU's budget only when the preferred task dispatches.
        next_expedite_ =
            now > UINT64_MAX - expedited_interval_ns ? UINT64_MAX : now + expedited_interval_ns;
    } else
        t = task(ready_.eligible(account_.virtual_time()));
    if (t) {
#if TUNIX_KEY_LATENCY_PROFILE
        trace_decision(now, t == traced_wake_ ? WakeDecision::idle : WakeDecision::deferred);
#endif
        unindex(*t);
        t->state_ = FairState::running;
        current_ = t;
        protection_left_ =
            protection_ns < t->account_.remaining() ? protection_ns : t->account_.remaining();
    } else {
        invariant(ready_.count() == 0);
    }
    out = t;
    return true;
}

void FairPolicy::unlink(FairTask& t) {
    t.owner_ = nullptr;
    t.state_ = FairState::detached;
    --owned_;
}

bool FairPolicy::stop(uint64_t now, FairStop disposition) {
    if (!current_ ||
        (disposition != FairStop::ready && disposition != FairStop::blocked &&
         disposition != FairStop::retired) ||
        !advance(now))
        return false;
    auto& t = *current_;
    if (disposition == FairStop::blocked) {
        t.blocked_at_ = now;
        t.blocked_burst_ns_ = t.burst_ns_;
        t.burst_ns_ = 0;
    }
    current_ = nullptr;
    protection_left_ = 0;
    if (disposition == FairStop::retired) {
        invariant(account_.remove(t.account_));
        unlink(t);
    } else if (disposition == FairStop::ready) {
        t.state_ = FairState::ready;
        index(t);
    } else {
        block(t);
    }
    prune();
    return true;
}

void FairPolicy::block(FairTask& task) {
    if (account_.eligible(task.account_)) {
        invariant(account_.remove(task.account_));
        task.state_ = FairState::sleeping;
    } else {
        task.state_ = FairState::delayed;
        invariant(account_.delay(task.account_));
    }
}

bool FairPolicy::block_ready(FairTask& task, uint64_t now) {
    if (task.owner_ != this || task.state_ != FairState::ready || !advance(now))
        return false;
    unindex(task);
    block(task);
    prune();
    return true;
}

bool FairPolicy::detach_current(FairTask& t, uint64_t now, int64_t& lag) {
    if (current_ != &t || !advance(now) || !account_.lag(t.account_, lag))
        return false;
    current_ = nullptr;
    protection_left_ = 0;
    invariant(account_.remove(t.account_));
    unlink(t);
    prune();
    return true;
}

bool FairPolicy::retire(FairTask& t, uint64_t now) {
    if (t.owner_ != this || t.state_ == FairState::running || !advance(now))
        return false;
    unindex(t);
    if (t.account_.resident())
        invariant(account_.remove(t.account_));
    unlink(t);
    prune();
    return true;
}

bool FairPolicy::extract(FairTask& t, uint64_t now, int64_t& lag) {
    if (t.owner_ != this || t.state_ == FairState::running || !advance(now))
        return false;
    normalize(t); // Time advancement may have settled a delayed sleeper's debt.
    int64_t value = 0;
    if (t.account_.resident() && !account_.lag(t.account_, value))
        return false;
    unindex(t);
    if (t.account_.resident())
        invariant(account_.remove(t.account_));
    unlink(t);
    prune();
    lag = value;
    return true;
}

bool FairPolicy::reweight(FairTask& t, uint64_t now, uint32_t weight) {
    if (t.owner_ != this || !weight || weight > FairAccount::maximum_weight || !advance(now))
        return false;
    normalize(t);
    if (t.state_ == FairState::sleeping) {
        // Temporarily attach to a private empty ledger: change the divisor and
        // carry without resetting the request, without affecting this domain.
        FairAccount temporary;
        invariant(temporary.attach(t.account_));
        invariant(temporary.reweight(t.account_, weight));
        invariant(temporary.remove(t.account_));
        return true;
    }
    if (t.state_ == FairState::ready)
        invariant(ready_.remove(t.node_));
    bool changed = account_.reweight(t.account_, weight);
    if (!changed && rebase())
        changed = account_.reweight(t.account_, weight);
    index(t);
    prune();
    return changed;
}

bool FairPolicy::set_latency(FairTask& t, uint64_t now, tunix_latency_hint hint) {
    if (t.owner_ != this || !advance(now))
        return false;
    t.latency_ = hint;
    return true;
}

bool FairPolicy::request_length(FairTask& t, uint64_t now, uint64_t request_ns) {
    if (t.owner_ != this || !request_ns || request_ns > FairAccount::maximum_request ||
        !advance(now))
        return false;
    normalize(t);
    if (t.state_ == FairState::sleeping) {
        FairAccount temporary;
        invariant(temporary.attach(t.account_));
        invariant(temporary.request_length(t.account_, request_ns));
        invariant(temporary.remove(t.account_));
    } else {
        invariant(account_.request_length(t.account_, request_ns));
    }
    return true;
}

bool FairPolicy::lag(const FairTask& t, int64_t& value) const {
    if (t.owner_ != this)
        return false;
    if (t.state() == FairState::sleeping) {
        value = 0;
        return true;
    }
    return account_.lag(t.account_, value);
}

bool FairPolicy::observe(uint64_t now, FairDecision& decision) {
    if (!advance(now))
        return false;
    FairDecision next;
    auto* candidate = task(ready_.eligible(account_.virtual_time()));
    if (!current_) {
        next.candidate = candidate;
        next.after_ns = candidate ? 0 : UINT64_MAX;
    } else if (candidate && (!account_.eligible(current_->account_) ||
                             earlier(candidate->node_, current_->node_))) {
        next.candidate = candidate;
        next.preempt = true;
        next.after_ns = 0;
    } else {
        next.candidate = current_;
        if (account_.count() > 1) {
            next.after_ns = current_->account_.remaining();
            int64_t runtime;
            if (ready_.runtime_before(current_->node_, runtime)) {
                uint64_t event;
                if (!account_.eligibility_after_runtime(runtime, event))
                    return false;
                if (event < next.after_ns)
                    next.after_ns = event;
            }
            if (account_.first_delayed(runtime)) {
                uint64_t event;
                if (!account_.eligibility_after_runtime(runtime, event))
                    return false;
                if (event < next.after_ns)
                    next.after_ns = event;
            }
        }
    }
#if TUNIX_KEY_LATENCY_PROFILE
    const bool protected_wake = traced_wake_ && next.candidate == traced_wake_ && current_ &&
                                protection_left_ && next.after_ns < protection_left_;
#endif
    if (current_ && protection_left_ && next.after_ns < protection_left_) {
        // Only defer an otherwise due event. Do not introduce a timer for a
        // sole runner or shorten a later request boundary. Every observation
        // still charges/prunes; wakeups cannot renew this interval.
        next.candidate = current_;
        next.preempt = false;
        next.after_ns = protection_left_ < current_->account_.remaining()
                            ? protection_left_
                            : current_->account_.remaining();
    }
    // An existing handoff or imminent fair boundary can take the reservation
    // in begin(). Interrupt the runner early only when the next ordinary
    // scheduling opportunity would arrive later than the expedited quantum.
    if (auto* urgent = expedited(now);
        urgent && (!current_ || next.after_ns > expedited_dispatch_ns)) {
        next.candidate = urgent;
        next.preempt = current_ != nullptr;
        next.after_ns = 0;
    }
#if TUNIX_KEY_LATENCY_PROFILE
    if (traced_wake_) {
        using enum WakeDecision;
        const auto reason = next.candidate == traced_wake_               ? selected
                            : protected_wake                             ? protected_dispatch
                            : !account_.eligible(traced_wake_->account_) ? ineligible
                                                                         : later_deadline;
        trace_decision(now, reason);
    }
#endif
    decision = next;
    return true;
}
}
