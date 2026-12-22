// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_account.hpp>

namespace kernel::sched {
namespace {
using Wide = __int128;
using UnsignedWide = unsigned __int128;

// Bounded 128/64 division using x86 DIV, not a freestanding libgcc dependency.
// high < divisor is precisely the no-quotient-overflow precondition for DIVQ.
bool divide(UnsignedWide numerator, uint64_t divisor, uint64_t& quotient, uint64_t& remainder) {
    const auto high = uint64_t(numerator >> 64), low = uint64_t(numerator);
    if (!divisor || high >= divisor)
        return false;
    asm("divq %[divisor]"
        : "=a"(quotient), "=d"(remainder)
        : "a"(low), "d"(high), [divisor] "r"(divisor)
        : "cc");
    return true;
}

bool rounded(Wide numerator, uint64_t divisor, bool upward, int64_t& out) {
    // All callers' products are bounded well below signed 128-bit limits.
    const bool negative = numerator < 0;
    uint64_t quotient, remainder;
    if (!divide(UnsignedWide(negative ? -numerator : numerator), divisor, quotient, remainder))
        return false;
    Wide result = negative ? -Wide(quotient) : Wide(quotient);
    if (remainder && upward && !negative)
        ++result;
    if (remainder && !upward && negative)
        --result;
    if (result < INT64_MIN || result > INT64_MAX)
        return false;
    out = int64_t(result);
    return true;
}

bool valid_weight(uint32_t weight) {
    return weight && weight <= FairAccount::maximum_weight;
}

bool valid_request(uint64_t request) {
    return request && request <= FairAccount::maximum_request;
}

bool coordinates(Wide runtime, uint64_t remaining, uint32_t remainder, uint32_t weight, int64_t& v,
                 int64_t& d) {
    const auto length = (remaining * FairAccount::scale + remainder + weight - 1) / weight;
    const Wide deadline = runtime + length;
    if (runtime < -FairAccount::coordinate_limit || runtime > FairAccount::coordinate_limit ||
        deadline > FairAccount::coordinate_limit)
        return false;
    v = int64_t(runtime);
    d = int64_t(deadline);
    return true;
}
}

bool FairEntity::initialize(uint32_t weight, uint64_t request_ns) {
    if (owner_ || !valid_weight(weight) || !valid_request(request_ns))
        return false;
    weight_ = weight;
    request_ = remaining_ = request_ns;
    remainder_ = 0;
    node_.runtime = 0;
    node_.deadline = int64_t((request_ns * FairAccount::scale + weight - 1) / weight);
    return true;
}

int64_t FairEntity::runtime() const {
    return owner_ && !attached() ? 0 : int64_t(node_.runtime - (owner_ ? owner_->origin_ : 0));
}

int64_t FairEntity::deadline() const {
    return owner_ && !attached()
               ? int64_t((remaining_ * FairAccount::scale + remainder_ + weight_ - 1) / weight_)
               : int64_t(node_.deadline - (owner_ ? owner_->origin_ : 0));
}

int64_t FairAccount::virtual_time() const {
    if (!weight())
        return 0;
    int64_t result = 0;
    // A weighted mean of bounded coordinates is itself bounded.
    rounded(sum(), weight(), false, result);
    return result;
}

bool FairAccount::attach(FairEntity& e, int64_t lag) {
    if (e.owner_ || !valid_weight(e.weight_) || !valid_request(e.request_) ||
        residents_ == maximum_members)
        return false;
    int64_t placed = 0;
    if (weight() && !rounded(sum() * e.weight_ - Wide(lag) * (weight() + e.weight_),
                             weight() * e.weight_, true, placed))
        return false;
    int64_t runtime, deadline;
    if (!coordinates(placed, e.remaining_, e.remainder_, e.weight_, runtime, deadline))
        return false;

    e.node_.runtime = origin_ + runtime;
    e.node_.deadline = origin_ + deadline;
    e.node_.weight = e.weight_;
    e.node_.active = true;
    e.node_.delayed = false;
    e.owner_ = this;
    ledger_.insert(e.node_);
    ++residents_;
    return true;
}

bool FairAccount::remove(FairEntity& e) {
    if (e.owner_ != this)
        return false;
    const auto runtime = e.runtime(), deadline = e.deadline();
    ledger_.remove(e.node_);
    --residents_;
    e.owner_ = nullptr;
    e.node_.runtime = runtime;
    e.node_.deadline = deadline;
    return true;
}

bool FairAccount::lag(const FairEntity& e, int64_t& out) const {
    return e.owner_ == this && e.attached() &&
           rounded((sum() - Wide(e.runtime()) * weight()) * e.weight_, weight(), false, out);
}

bool FairAccount::charge(FairEntity& e, uint64_t elapsed_ns) {
    if (e.owner_ != this || !e.attached() || e.node_.delayed)
        return false;
    const auto remaining = elapsed_ns < e.remaining_
                               ? e.remaining_ - elapsed_ns
                               : e.request_ - (elapsed_ns - e.remaining_) % e.request_;
    if (count() == 1) {
        // With no relative coordinates to preserve, reset the common origin.
        // A tickless sole runner can execute for arbitrarily many whole ns;
        // neither a maintenance tick nor a huge virtual quotient is needed.
        const auto remainder = ((elapsed_ns % e.weight_) * scale + e.remainder_) % e.weight_;
        ledger_.remove(e.node_);
        e.node_.runtime = origin_;
        e.node_.deadline = origin_ + (remaining * scale + remainder + e.weight_ - 1) / e.weight_;
        e.remaining_ = remaining;
        e.remainder_ = uint32_t(remainder);
        ledger_.insert(e.node_);
        return true;
    }
    uint64_t delta, remainder;
    if (!divide(UnsignedWide(elapsed_ns) * scale + e.remainder_, e.weight_, delta, remainder))
        return false;
    int64_t runtime, deadline;
    if (!coordinates(Wide(e.runtime()) + delta, remaining, uint32_t(remainder), e.weight_, runtime,
                     deadline))
        return false;

    ledger_.remove(e.node_);
    e.node_.runtime = origin_ + runtime;
    e.node_.deadline = origin_ + deadline;
    ledger_.insert(e.node_);
    e.remaining_ = remaining;
    e.remainder_ = uint32_t(remainder);
    return true;
}

bool FairAccount::reweight(FairEntity& e, uint32_t weight) {
    if (e.owner_ != this || !valid_weight(weight) || !e.attached())
        return false;
    if (weight == e.weight_)
        return true;
    // Solve against the old exact average rather than rounding lag and V
    // separately. Coordinate rounding changes physical lag by less than one ns.
    int64_t placed;
    if (!rounded(sum() * (int64_t(weight) - e.weight_) +
                     Wide(e.weight_) * e.runtime() * this->weight(),
                 this->weight() * weight, true, placed))
        return false;
    // Pending fractional service belongs to this entity, including across a
    // weight change. Normalize it with the new divisor; never discard it.
    const auto pending = e.remainder_ / weight, remainder = e.remainder_ % weight;
    int64_t runtime, deadline;
    if (!coordinates(Wide(placed) + pending, e.remaining_, remainder, weight, runtime, deadline))
        return false;
    ledger_.remove(e.node_);
    e.weight_ = e.node_.weight = weight;
    e.node_.runtime = origin_ + runtime;
    e.node_.deadline = origin_ + deadline;
    ledger_.insert(e.node_);
    e.remainder_ = remainder;
    return true;
}

bool FairAccount::request_length(FairEntity& e, uint64_t request_ns) {
    if (e.owner_ != this || !valid_request(request_ns))
        return false;
    e.request_ = request_ns;
    return true;
}

bool FairAccount::eligible(const FairEntity& e) const {
    return e.owner_ == this && e.attached() && Wide(e.runtime()) * weight() <= sum();
}

bool FairAccount::eligibility_after(const FairEntity& e, uint64_t& ns) const {
    if (e.owner_ != this)
        return false;
    return eligibility_after_runtime(e.runtime(), ns);
}

bool FairAccount::eligibility_after_runtime(int64_t runtime, uint64_t& ns) const {
    if (!weight() || runtime < -coordinate_limit || runtime > coordinate_limit)
        return false;
    const Wide gap = Wide(runtime) * weight() - sum();
    if (gap <= 0) {
        ns = 0;
        return true;
    }
    uint64_t remainder, quotient;
    // The running entity may retain up to weight-1 scaled service units in
    // its remainder instead of advancing sum_. Include that maximum delay;
    // the whole-ns event adds less than 1 + (maximum_weight - 1) / scale ns.
    if (!divide(UnsignedWide(gap) + maximum_weight - 1, scale, quotient, remainder) ||
        (remainder && quotient == UINT64_MAX))
        return false;
    ns = quotient + (remainder != 0);
    return true;
}

bool FairAccount::rebase(int64_t& offset) {
    const auto shift = virtual_time();
    const auto total = ledger_.total();
    const auto origin = origin_ + shift;
    constexpr Wide epoch_limit = Wide(1) << 88;
    if (origin < -epoch_limit || origin > epoch_limit ||
        (total.count &&
         (total.minimum - origin < -coordinate_limit || total.maximum - origin > coordinate_limit)))
        return false;
    origin_ = origin;
    offset = shift;
    return true;
}

bool FairAccount::delay(FairEntity& e) {
    if (e.owner_ != this || !e.attached() || e.node_.delayed)
        return false;
    ledger_.remove(e.node_);
    e.node_.delayed = true;
    ledger_.insert(e.node_);
    return true;
}

bool FairAccount::undelay(FairEntity& e) {
    if (e.owner_ != this || !e.attached() || !e.node_.delayed)
        return false;
    ledger_.remove(e.node_);
    e.node_.delayed = false;
    ledger_.insert(e.node_);
    return true;
}

bool FairAccount::first_delayed(int64_t& runtime) const {
    const auto debt = ledger_.delayed();
    if (!debt.count)
        return false;
    runtime = int64_t(debt.minimum - origin_);
    return true;
}
}
