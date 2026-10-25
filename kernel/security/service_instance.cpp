#include <kernel/service_instance.hpp>

namespace kernel::service_instance {
namespace {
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
    if (lease.owner_ != this || (lease.active_ && !lease.closed_)) {
        return false;
    }
    --retained_[index(lease.profile_->role)];
    lease.owner_ = nullptr;
    lease.profile_ = nullptr;
    lease.incarnation_ = lease.image_ = 0;
    lease.active_ = lease.closed_ = false;
    return true;
}
}
