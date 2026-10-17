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
    return a.deadline < b.deadline || (a.deadline == b.deadline && a.identity < b.identity);
}
}

bool FairTask::initialize(uint64_t identity, uint32_t weight, uint64_t request_ns) {
    if (owner_ || !identity || !account_.initialize(weight, request_ns))
        return false;
    node_.identity = identity;
    return true;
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
    else if (t.state_ == FairState::delayed)
        invariant(delayed_.insert(t.node_));
}

void FairPolicy::unindex(FairTask& t) {
    if (t.state_ == FairState::ready)
        invariant(ready_.remove(t.node_));
    else if (t.state_ == FairState::delayed)
        invariant(delayed_.remove(t.node_));
}

bool FairPolicy::rebase() {
    int64_t offset;
    if (!account_.rebase(offset))
        return false;
    // Ledger admission bounds guarantee these translations fit int64_t.
    invariant(ready_.translate(offset) && delayed_.translate(offset));
    if (current_)
        sync(*current_);
    return true;
}

void FairPolicy::prune() {
    while (auto* t = task(delayed_.eligible(account_.virtual_time()))) {
        invariant(delayed_.remove(t->node_));
        invariant(account_.remove(t->account_));
        t->state_ = FairState::sleeping;
        // Keep the policy's lifetime lease. Wake/retire may still refer to t,
        // but it no longer affects virtual time and has no selectable node.
    }
}

bool FairPolicy::advance(uint64_t now) {
    if (clock_started_ && now < observed_)
        return false;
    if (current_ && now != observed_) {
        const auto elapsed = now - observed_;
        if (!account_.charge(current_->account_, elapsed)) {
            if (!rebase() || !account_.charge(current_->account_, elapsed))
                return false;
        }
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
    if (t.state_ == FairState::sleeping) {
        if (!attach(t, 0))
            return false;
    } else {
        unindex(t);
    }
    t.state_ = FairState::ready;
    index(t);
    prune();
    return true;
}

bool FairPolicy::begin(uint64_t now, FairTask*& out, uint64_t protection_ns) {
    if (current_ || protection_ns > FairAccount::maximum_request || !advance(now))
        return false;
    auto* t = task(ready_.eligible(account_.virtual_time()));
    if (t) {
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
    current_ = nullptr;
    protection_left_ = 0;
    if (disposition == FairStop::retired) {
        invariant(account_.remove(t.account_));
        unlink(t);
    } else if (disposition == FairStop::ready) {
        t.state_ = FairState::ready;
        index(t);
    } else if (account_.eligible(t.account_)) {
        invariant(account_.remove(t.account_));
        t.state_ = FairState::sleeping;
    } else {
        t.state_ = FairState::delayed;
        index(t);
    }
    prune();
    return true;
}

bool FairPolicy::retire(FairTask& t, uint64_t now) {
    if (t.owner_ != this || t.state_ == FairState::running || !advance(now))
        return false;
    unindex(t);
    if (t.account_.attached())
        invariant(account_.remove(t.account_));
    unlink(t);
    prune();
    return true;
}

bool FairPolicy::extract(FairTask& t, uint64_t now, int64_t& lag) {
    if (t.owner_ != this || t.state_ != FairState::ready || !advance(now))
        return false;
    int64_t value;
    if (!account_.lag(t.account_, value))
        return false;
    unindex(t);
    invariant(account_.remove(t.account_));
    unlink(t);
    prune();
    lag = value;
    return true;
}

bool FairPolicy::reweight(FairTask& t, uint64_t now, uint32_t weight) {
    if (t.owner_ != this || !weight || weight > FairAccount::maximum_weight || !advance(now))
        return false;
    if (t.state_ == FairState::sleeping) {
        // Temporarily attach to a private empty ledger: change the divisor and
        // carry without resetting the request, without affecting this domain.
        FairAccount temporary;
        invariant(temporary.attach(t.account_));
        invariant(temporary.reweight(t.account_, weight));
        invariant(temporary.remove(t.account_));
        return true;
    }
    unindex(t);
    bool changed = account_.reweight(t.account_, weight);
    if (!changed && rebase())
        changed = account_.reweight(t.account_, weight);
    index(t);
    prune();
    return changed;
}

bool FairPolicy::request_length(FairTask& t, uint64_t now, uint64_t request_ns) {
    if (t.owner_ != this || !request_ns || request_ns > FairAccount::maximum_request ||
        !advance(now))
        return false;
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
    if (t.state_ == FairState::sleeping) {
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
            if (auto* sleeper = task(delayed_.eligible(INT64_MAX))) {
                uint64_t event;
                if (!account_.eligibility_after(sleeper->account_, event))
                    return false;
                if (event < next.after_ns)
                    next.after_ns = event;
            }
        }
    }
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
    decision = next;
    return true;
}
}
