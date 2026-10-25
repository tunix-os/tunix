#include <kernel/service_instance.hpp>

namespace kernel::service_instance {
namespace {
using service_policy::Budget;
constexpr uint64_t Budget::* fields[]{&Budget::device_grants, &Budget::dma_bytes,
                                      &Budget::dma_objects, &Budget::irq_routes,
                                      &Budget::publications};

bool empty(const Budget& budget) {
    return !budget.device_grants && !budget.dma_bytes && !budget.dma_objects &&
           !budget.irq_routes && !budget.publications;
}

unsigned index(Role role) {
    switch (role) {
    case Role::init:
        return 0;
    case Role::edu_driver:
        return 1;
    default:
        return 2;
    }
}
}

bool Ledger::reserve(Lease& lease, Role role, uint64_t incarnation, uint64_t image) {
    const auto* profile = service_policy::lookup(role);
    if (lease.owner_ || !profile || index(role) >= 2 || !incarnation || !image ||
        !service_policy::instance_fits(retained_[index(role)], *profile)) {
        return false;
    }
    ++retained_[index(role)];
    lease.owner_ = this;
    lease.profile_ = profile;
    lease.incarnation_ = incarnation;
    lease.image_ = image;
    lease.active_ = lease.closed_ = false;
    return true;
}

bool Ledger::activate(Lease& lease, uint64_t incarnation, uint64_t image) {
    if (lease.owner_ != this || lease.active_ || lease.closed_ ||
        lease.incarnation_ != incarnation || lease.image_ != image) {
        return false;
    }
    lease.active_ = true;
    return true;
}

Role Ledger::role(const Lease& lease, uint64_t incarnation, uint64_t image) const {
    return lease.owner_ == this && lease.active_ && !lease.closed_ &&
                   lease.incarnation_ == incarnation && lease.image_ == image
               ? lease.profile_->role
               : Role::none;
}

void Ledger::revoke(Lease& lease) {
    if (lease.owner_ == this) {
        lease.closed_ = true;
    }
}

bool Ledger::reclaim(Lease& lease) {
    if (!lease.owner_) {
        return true;
    }
    if (lease.owner_ != this || (lease.active_ && !lease.closed_) || !empty(lease.used_)) {
        return false;
    }
    --retained_[index(lease.profile_->role)];
    lease.owner_ = nullptr;
    lease.profile_ = nullptr;
    lease.incarnation_ = lease.image_ = 0;
    lease.active_ = lease.closed_ = false;
    return true;
}

bool Ledger::charge(Lease& lease, uint64_t incarnation, uint64_t image, const Budget& amount,
                    Charge& charge) {
    const auto current = role(lease, incarnation, image);
    if (current == Role::none || charge.owner_ || empty(amount) ||
        !service_policy::fits(lease.used_, amount, lease.profile_->per_instance) ||
        !service_policy::fits(used_[index(current)], amount, lease.profile_->total)) {
        return false;
    }
    for (auto field : fields) {
        lease.used_.*field += amount.*field;
        used_[index(current)].*field += amount.*field;
    }
    charge.owner_ = this;
    charge.lease_ = &lease;
    charge.amount_ = amount;
    return true;
}

bool Ledger::release(Charge& charge) {
    if (!charge.owner_) {
        return true;
    }
    if (charge.owner_ != this || charge.lease_->owner_ != this) {
        return false;
    }
    auto& lease = *charge.lease_;
    auto& total = used_[index(lease.profile_->role)];
    if (!service_policy::fits({}, charge.amount_, lease.used_) ||
        !service_policy::fits({}, charge.amount_, total)) {
        return false;
    }
    for (auto field : fields) {
        lease.used_.*field -= charge.amount_.*field;
        total.*field -= charge.amount_.*field;
    }
    charge.owner_ = nullptr;
    charge.lease_ = nullptr;
    charge.amount_ = {};
    return true;
}
}
