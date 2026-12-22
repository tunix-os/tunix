// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_admission.hpp>

namespace kernel::device {
namespace {
bool valid(const DeviceLimits& limits) {
    return limits.dma_bytes && !(limits.dma_bytes & 4095) && limits.dma_objects &&
           limits.dma_objects <= limits.dma_bytes / 4096 && limits.dma_access &&
           !(limits.dma_access & ~(device_read | device_write)) &&
           limits.iova.begin < limits.iova.end && !(limits.iova.begin & 4095) &&
           !(limits.iova.end & 4095) && limits.dma_bytes <= limits.iova.end - limits.iova.begin;
}
}

bool within(const DeviceLimits& requested, const DeviceLimits& ceiling) {
    return valid(requested) && valid(ceiling) && requested.dma_bytes <= ceiling.dma_bytes &&
           requested.dma_objects <= ceiling.dma_objects &&
           requested.irq_routes <= ceiling.irq_routes &&
           !(requested.dma_access & ~ceiling.dma_access) && ceiling.iova.contains(requested.iova);
}

bool valid_policy(const DevicePolicy& policy) {
    if (!policy.id || !policy.vendor || policy.vendor == UINT16_MAX ||
        policy.class_code > 0xffffff || policy.revision_first > policy.revision_last ||
        bool(policy.regions) != bool(policy.region_count) || !policy.effects || !*policy.effects ||
        !valid(policy.limits)) {
        return false;
    }
    for (size_t i = 0; i < policy.region_count; ++i) {
        const auto& region = policy.regions[i];
        Range range;
        if (region.bar >= 6 || (region.offset & 4095) || (region.bytes & 4095) ||
            !Range::from_size(region.offset, region.bytes, range)) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& other = policy.regions[j];
            if (other.bar == region.bar &&
                range.overlaps({other.offset, other.offset + other.bytes})) {
                return false;
            }
        }
    }
    return true;
}

bool matches(const DevicePolicy& policy, const pci::Function& function) {
    const uint8_t revision = function.class_revision;
    return valid_policy(policy) && !(function.header & 0x7f) && function.vendor == policy.vendor &&
           function.device_id == policy.device &&
           function.class_revision >> 8 == policy.class_code && revision >= policy.revision_first &&
           revision <= policy.revision_last;
}

bool GroupClaims::initialize(const pci::Discovery& discovery, const pci::Catalog& catalog) {
    if (attempted_) {
        return false;
    }
    attempted_ = true;
    if (discovery.state != pci::DiscoveryState::complete || !catalog.epoch || !catalog.count ||
        catalog.count > catalog.records.size ||
        catalog.count > discovery.inventory.functions.size ||
        catalog.count != discovery.inventory.count || !catalog.groups ||
        catalog.groups > catalog.count) {
        return false;
    }
    OwnedArray<bool> seen;
    if (!owners_.ensure(catalog.groups) || !seen.ensure(catalog.groups))
        return false;
    size_t groups = 0;
    for (size_t i = 0; i < catalog.count; ++i) {
        const auto& record = catalog.records[i];
        if (!(record.address == discovery.inventory.functions[i].address) || !record.group ||
            record.group > catalog.groups || (record.obligations & pci::incomplete_inventory)) {
            return false;
        }
        if (!seen[record.group - 1]) {
            seen[record.group - 1] = true;
            ++groups;
        }
    }
    if (groups != catalog.groups) {
        return false;
    }
    discovery_ = &discovery;
    catalog_ = &catalog;
    epoch_ = catalog.epoch;
    count_ = catalog.count;
    groups_ = catalog.groups;
    return true;
}

bool GroupClaims::current() const {
    return catalog_ && discovery_ && catalog_->epoch == epoch_ && catalog_->count == count_ &&
           catalog_->groups == groups_ && discovery_->state == pci::DiscoveryState::complete &&
           discovery_->inventory.count == count_;
}

AdmissionError GroupClaims::review(const GroupAuthority& authority, uint64_t record,
                                   const DeviceLimits& requested, AdmissionProvider provider,
                                   UnitIdentity& unit) const {
    unit = {};
    if (!current() || authority.epoch != epoch_) {
        return AdmissionError::stale;
    }
    const auto* target = catalog_->lookup(epoch_, record);
    if (!target || !authority.manager || !provider.member) {
        return AdmissionError::invalid;
    }
    if (!authority.policy ||
        !matches(*authority.policy, discovery_->inventory.functions[record - 1])) {
        return AdmissionError::policy;
    }
    if (target->group != authority.group || !within(authority.limits, authority.policy->limits) ||
        !within(requested, authority.limits)) {
        return AdmissionError::scope;
    }
    constexpr uint32_t allowed = pci::firmware_handoff | pci::resource_claims | pci::dma_isolation |
                                 pci::service_policy | pci::diagnostic_function |
                                 pci::bridge_management;
    for (size_t i = 0; i < count_; ++i) {
        const auto& member = catalog_->records[i];
        if (member.group != authority.group) {
            continue;
        }
        const auto& function = discovery_->inventory.functions[i];
        if (!(member.address == function.address) || function.ambiguous_capabilities ||
            (member.obligations & ~allowed)) {
            return AdmissionError::unsupported;
        }
        UnitIdentity covered;
        if (!provider.member(provider.context, i + 1, function, member, authority, requested,
                             i + 1 == record, covered) ||
            !covered.unit || !covered.epoch) {
            return AdmissionError::protection;
        }
        if (unit.unit && !(unit == covered)) {
            return AdmissionError::unsupported;
        }
        unit = covered;
    }
    return unit.unit ? AdmissionError::none : AdmissionError::invalid;
}

AdmissionError GroupClaims::acquire(const GroupAuthority& authority, uint64_t record,
                                    const DeviceLimits& requested, AdmissionProvider provider,
                                    Lifecycle& lifecycle, GroupLease& lease) {
    if (lease.held() || lifecycle.phase() != Phase::preparing || lifecycle.pending() ||
        lifecycle.hardware_published() || !lifecycle.stamp().generation) {
        return AdmissionError::invalid;
    }
    if (!current() || authority.epoch != epoch_) {
        return AdmissionError::stale;
    }
    if (!authority.group || authority.group > groups_) {
        return AdmissionError::scope;
    }
    if (owners_[authority.group - 1]) {
        return AdmissionError::busy;
    }
    for (size_t i = 0; i < groups_; ++i) {
        if (owners_[i] && owners_[i]->lifecycle_ == &lifecycle) {
            return AdmissionError::invalid;
        }
    }
    UnitIdentity unit;
    const auto result = review(authority, record, requested, provider, unit);
    if (result != AdmissionError::none) {
        return result;
    }
    lease.registry_ = this;
    lease.authority_ = authority;
    lease.requested_ = requested;
    lease.unit_ = unit;
    lease.lifecycle_ = &lifecycle;
    lease.record_ = record;
    lease.closed_ = false;
    owners_[authority.group - 1] = &lease;
    return AdmissionError::none;
}

bool GroupClaims::owns(const GroupLease& lease) const {
    return lease.registry_ == this && lease.authority_.group && lease.authority_.group <= groups_ &&
           owners_[lease.authority_.group - 1] == &lease;
}

bool GroupClaims::close(GroupLease& lease) {
    if (!owns(lease)) {
        return false;
    }
    lease.closed_ = true;
    Stamp stamp;
    return lease.lifecycle_->revoke(stamp);
}

AdmissionError GroupClaims::revalidate(const GroupAuthority& authority, AdmissionProvider provider,
                                       GroupLease& lease) {
    if (!owns(lease) || lease.closed_ || lease.lifecycle_->phase() != Phase::preparing) {
        return AdmissionError::invalid;
    }
    AdmissionError result = AdmissionError::scope;
    UnitIdentity unit;
    if (authority.manager == lease.authority_.manager &&
        authority.group == lease.authority_.group && authority.policy == lease.authority_.policy) {
        result = review(authority, lease.record_, lease.requested_, provider, unit);
        if (result == AdmissionError::none && !(unit == lease.unit_)) {
            result = AdmissionError::stale;
        }
    }
    if (result != AdmissionError::none) {
        close(lease); // Failure closes admission but never releases ownership.
    }
    return result;
}

bool GroupClaims::release(GroupLease& lease) {
    if (!owns(lease) || !lease.lifecycle_->reusable()) {
        return false;
    }
    owners_[lease.authority_.group - 1] = nullptr;
    lease.registry_ = nullptr;
    lease.lifecycle_ = nullptr;
    lease.closed_ = true;
    return true;
}
}
