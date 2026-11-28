#include <kernel/service_instance.hpp>

namespace kernel::service_instance {
namespace {
using service_policy::Budget;
constexpr uint64_t Budget::* fields[]{&Budget::device_grants, &Budget::dma_bytes,
                                      &Budget::dma_objects,   &Budget::irq_routes,
                                      &Budget::publications,  &Budget::filesystem_instances};

bool empty(const Budget& budget) {
    return !budget.device_grants && !budget.dma_bytes && !budget.dma_objects &&
           !budget.irq_routes && !budget.publications && !budget.filesystem_instances;
}

unsigned index(Role role) {
    return uint32_t(role) - 1;
}
}

bool Ledger::prepare_devices(uint64_t epoch, size_t records, size_t nics) {
    if (catalog_epoch_ || !epoch || nics > records || nics > UINT32_MAX / instances_per_device)
        return false;
    const auto* profile = service_policy::lookup(Role::nic_driver);
    if (!profile)
        return false;
    const auto instances = uint32_t(nics * instances_per_device);
    for (auto field : fields)
        if (instances && profile->per_instance.*field > UINT64_MAX / instances)
            return false;
    if (!devices_.allocate(records))
        return false;
    nic_instances_ = instances;
    // The per-instance profile fixes the cost of a reviewed NIC. The aggregate
    // reserve scales with enrolled devices, including their replacement slots.
    for (auto field : fields)
        nic_total_.*field = profile->per_instance.*field * nic_instances_;
    catalog_epoch_ = epoch;
    return true;
}

bool Ledger::reserve(Lease& lease, Role role, uint64_t incarnation, uint64_t image) {
    const auto* profile = service_policy::lookup(role);
    if (lease.owner_ || !profile || index(role) >= service_image::role_count || !incarnation ||
        !image || (role == Role::nic_driver ? retained_[index(role)] >= nic_instances_
                                           : !service_policy::instance_fits(retained_[index(role)], *profile))) {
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
    if (lease.device_.valid()) {
        auto& retained = devices_[lease.device_.record - 1].retained[index(lease.profile_->role)];
        if (!retained)
            return false;
        --retained;
        lease.device_ = {};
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
        !service_policy::fits(used_[index(current)], amount,
                              current == Role::nic_driver ? nic_total_ : lease.profile_->total)) {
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

DeviceIdentity Ledger::device(const Lease& lease) const {
    return lease.owner_ == this ? lease.device_ : DeviceIdentity{};
}

bool Ledger::charge_device(Lease& lease, uint64_t incarnation, uint64_t image,
                           DeviceIdentity identity, const Budget& amount, Charge& resource) {
    const auto current = role(lease, incarnation, image);
    if (!identity.valid() || current == Role::none || !lease.device_.empty() ||
        !lease.profile_->device_count || amount.device_grants != 1)
        return false;
    if (identity.epoch != catalog_epoch_ || identity.record > devices_.size)
        return false;
    auto& retained = devices_[identity.record - 1].retained[index(current)];
    if (retained == instances_per_device || !charge(lease, incarnation, image, amount, resource))
        return false;
    ++retained;
    lease.device_ = identity;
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
