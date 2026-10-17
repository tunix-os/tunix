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
    runtime_ = 0;
    deadline_ = int64_t((request_ns * FairAccount::scale + weight - 1) / weight);
    return true;
}

int64_t FairAccount::virtual_time() const {
    if (!weight_)
        return 0;
    int64_t result = 0;
    // A weighted mean of bounded coordinates is itself bounded.
    rounded(sum_, weight_, false, result);
    return result;
}

bool FairAccount::attach(FairEntity& e, int64_t lag) {
    if (e.owner_ || !valid_weight(e.weight_) || !valid_request(e.request_) ||
        count_ == maximum_members)
        return false;
    int64_t placed = 0;
    if (weight_ && !rounded(sum_ * e.weight_ - Wide(lag) * (weight_ + e.weight_),
                            weight_ * e.weight_, true, placed))
        return false;
    int64_t runtime, deadline;
    if (!coordinates(placed, e.remaining_, e.remainder_, e.weight_, runtime, deadline))
        return false;

    e.runtime_ = runtime;
    e.deadline_ = deadline;
    e.owner_ = this;
    e.previous_ = nullptr;
    e.next_ = first_;
    if (first_)
        first_->previous_ = &e;
    first_ = &e;
    sum_ += Wide(e.weight_) * runtime;
    weight_ += e.weight_;
    ++count_;
    return true;
}

bool FairAccount::remove(FairEntity& e) {
    if (e.owner_ != this)
        return false;
    sum_ -= Wide(e.weight_) * e.runtime_;
    weight_ -= e.weight_;
    --count_;
    if (e.previous_)
        e.previous_->next_ = e.next_;
    else
        first_ = e.next_;
    if (e.next_)
        e.next_->previous_ = e.previous_;
    e.owner_ = nullptr;
    e.previous_ = e.next_ = nullptr;
    return true;
}

bool FairAccount::lag(const FairEntity& e, int64_t& out) const {
    return e.owner_ == this &&
           rounded((sum_ - Wide(e.runtime_) * weight_) * e.weight_, weight_, false, out);
}

bool FairAccount::charge(FairEntity& e, uint64_t elapsed_ns) {
    if (e.owner_ != this)
        return false;
    const auto remaining = elapsed_ns < e.remaining_
                               ? e.remaining_ - elapsed_ns
                               : e.request_ - (elapsed_ns - e.remaining_) % e.request_;
    if (count_ == 1) {
        // With no relative coordinates to preserve, reset the common origin.
        // A tickless sole runner can execute for arbitrarily many whole ns;
        // neither a maintenance tick nor a huge virtual quotient is needed.
        const auto remainder = ((elapsed_ns % e.weight_) * scale + e.remainder_) % e.weight_;
        e.runtime_ = 0;
        e.deadline_ = int64_t((remaining * scale + remainder + e.weight_ - 1) / e.weight_);
        e.remaining_ = remaining;
        e.remainder_ = uint32_t(remainder);
        sum_ = 0;
        return true;
    }
    uint64_t delta, remainder;
    if (!divide(UnsignedWide(elapsed_ns) * scale + e.remainder_, e.weight_, delta, remainder))
        return false;
    int64_t runtime, deadline;
    if (!coordinates(Wide(e.runtime_) + delta, remaining, uint32_t(remainder), e.weight_, runtime,
                     deadline))
        return false;

    sum_ += Wide(e.weight_) * (Wide(runtime) - e.runtime_);
    e.runtime_ = runtime;
    e.deadline_ = deadline;
    e.remaining_ = remaining;
    e.remainder_ = uint32_t(remainder);
    return true;
}

bool FairAccount::reweight(FairEntity& e, uint32_t weight) {
    if (e.owner_ != this || !valid_weight(weight))
        return false;
    if (weight == e.weight_)
        return true;
    // Solve against the old exact average rather than rounding lag and V
    // separately. Coordinate rounding changes physical lag by less than one ns.
    int64_t placed;
    if (!rounded(sum_ * (int64_t(weight) - e.weight_) + Wide(e.weight_) * e.runtime_ * weight_,
                 weight_ * weight, true, placed))
        return false;
    // Pending fractional service belongs to this entity, including across a
    // weight change. Normalize it with the new divisor; never discard it.
    const auto pending = e.remainder_ / weight, remainder = e.remainder_ % weight;
    int64_t runtime, deadline;
    if (!coordinates(Wide(placed) + pending, e.remaining_, remainder, weight, runtime, deadline))
        return false;
    sum_ += Wide(weight) * runtime - Wide(e.weight_) * e.runtime_;
    weight_ = weight_ - e.weight_ + weight;
    e.weight_ = weight;
    e.runtime_ = runtime;
    e.deadline_ = deadline;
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
    return e.owner_ == this && Wide(e.runtime_) * weight_ <= sum_;
}

bool FairAccount::eligibility_after(const FairEntity& e, uint64_t& ns) const {
    if (e.owner_ != this)
        return false;
    return eligibility_after_runtime(e.runtime_, ns);
}

bool FairAccount::eligibility_after_runtime(int64_t runtime, uint64_t& ns) const {
    if (!weight_ || runtime < -coordinate_limit || runtime > coordinate_limit)
        return false;
    const Wide gap = Wide(runtime) * weight_ - sum_;
    if (gap <= 0) {
        ns = 0;
        return true;
    }
    uint64_t remainder, quotient;
    // The running entity may retain up to weight-1 scaled service units in
    // its remainder instead of advancing sum_. Include that maximum delay;
    // the returned whole-ns event is conservative by at most one extra ns.
    if (!divide(UnsignedWide(gap) + maximum_weight - 1, scale, quotient, remainder) ||
        (remainder && quotient == UINT64_MAX))
        return false;
    ns = quotient + (remainder != 0);
    return true;
}

bool FairAccount::rebase(int64_t& offset) {
    const auto shift = virtual_time();
    for (auto* e = first_; e; e = e->next_) {
        const Wide runtime = Wide(e->runtime_) - shift;
        const Wide deadline = Wide(e->deadline_) - shift;
        if (runtime < -coordinate_limit || runtime > coordinate_limit ||
            deadline > coordinate_limit)
            return false;
    }
    for (auto* e = first_; e; e = e->next_) {
        e->runtime_ -= shift;
        e->deadline_ -= shift;
    }
    sum_ -= Wide(shift) * weight_;
    offset = shift;
    return true;
}
}
