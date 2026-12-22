// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_admission.hpp>
#include <kernel/edu_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;
using namespace kernel::device;

namespace {
pci::Discovery discovery;
pci::Catalog catalog;
unsigned reviewed, exposed;
uint64_t rejected, split_unit, engine_epoch;
uint16_t acs;
int engine, other_engine;

bool config_read(void*, pci::Address address, uint16_t offset, unsigned, uint32_t& value) {
    value = 0;
    if (offset == 0x42) {
        value = (address.bus ? 0 : 4) << 4;
    } else if (offset == 0x104) {
        value = 0x1f | (uint32_t(acs) << 16);
    }
    return true;
}

void setup() {
    discovery = {};
    assert(discovery.roots.ensure(1));
    catalog = {};
    reviewed = exposed = 0;
    rejected = split_unit = 0;
    engine_epoch = 1;
    acs = 0x1f;
    discovery.state = pci::DiscoveryState::complete;
    discovery.count = 1;
    discovery.roots[0] = {{0, 0, 1}, pci::DiscoveryState::complete, {}, {}, 0, 0, 4, 2};
    assert(discovery.inventory.functions.ensure(4));
    discovery.inventory.count = 4;
    for (unsigned i = 0; i < 4; ++i) {
        auto& f = discovery.inventory.functions[i];
        f.address = {0, uint8_t(i ? 1 : 0), uint8_t(i == 3), uint8_t(i == 2)};
        f.vendor = edu::policy.vendor;
        f.device_id = edu::policy.device;
        f.class_revision = (edu::policy.class_code << 8) | 0x10;
        f.parent = i ? 0 : SIZE_MAX;
        f.capabilities[pci::pcie] = 0x40;
    }
    auto& bridge = discovery.inventory.functions[0];
    bridge.header = 1;
    bridge.secondary = bridge.subordinate = 1;
    bridge.capabilities[pci::acs] = 0x100;
    assert(pci::build_catalog(discovery, {nullptr, config_read, 4096}, 7, catalog));
    assert(catalog.groups == 3 && catalog.records[1].group == catalog.records[2].group);
}

bool review(void*, uint64_t record, const pci::Function&, const pci::CatalogRecord&,
            const GroupAuthority&, const DeviceLimits&, bool visible, UnitIdentity& unit) {
    reviewed |= 1u << (record - 1);
    if (visible) {
        exposed |= 1u << (record - 1);
    }
    // Synthetic trusted provider, not hardware evidence. Record 1 remains kernel
    // owned. Its refusal models the unresolved root-fabric fixture topology.
    if (record == 1 || record == rejected) {
        return false;
    }
    unit = {record == split_unit ? &other_engine : &engine, engine_epoch};
    return true;
}

AdmissionProvider provider{nullptr, review};

GroupAuthority authority(uint64_t record = 2) {
    return {catalog.epoch, 91, catalog.records[record - 1].group, &edu::policy, edu::policy.limits};
}

void retire_unpublished(GroupClaims& claims, GroupLease& lease, Lifecycle& lifecycle) {
    assert(claims.close(lease));
    assert(lifecycle.record_retirement(lifecycle.stamp(), software_retirement));
    assert(lifecycle.retire(lifecycle.stamp()));
    assert(claims.release(lease) && !lease.held());
    assert(!claims.release(lease));
}

void policies() {
    assert(valid_policy(edu::policy));
    assert(matches(edu::policy, discovery.inventory.functions[1]));
    auto wrong = discovery.inventory.functions[1];
    wrong.class_revision++;
    assert(!matches(edu::policy, wrong));
    wrong = discovery.inventory.functions[1];
    wrong.class_revision ^= 0x100;
    assert(!matches(edu::policy, wrong));
    wrong = discovery.inventory.functions[1];
    wrong.vendor++;
    assert(!matches(edu::policy, wrong));
    assert(!matches(edu::policy, discovery.inventory.functions[0]));

    auto limits = edu::policy.limits;
    limits.dma_bytes = 4096;
    limits.iova.end = 0x2000;
    limits.dma_access = device_read;
    assert(within(limits, edu::policy.limits));
    assert(!within(edu::policy.limits, limits));
    limits.dma_access = 4;
    assert(!within(limits, edu::policy.limits));
    limits = edu::policy.limits;
    limits.iova.end = UINT64_MAX;
    assert(!within(limits, edu::policy.limits));
    limits = edu::policy.limits;
    limits.dma_objects = 2;
    assert(!within(limits, edu::policy.limits));
    limits = edu::policy.limits;
    limits.irq_routes = 2;
    assert(!within(limits, edu::policy.limits));

    RegisterRegion regions[2]{{0, 4096, 0, true}, {4096, 4096, 0, true}};
    auto policy = edu::policy;
    policy.regions = nullptr;
    policy.region_count = 0;
    assert(valid_policy(policy));
    policy.regions = regions;
    policy.region_count = 2;
    assert(valid_policy(policy));
    regions[1].offset = 0;
    assert(!valid_policy(policy));
    regions[1].offset = UINT64_MAX - 4095;
    assert(!valid_policy(policy));
    policy.region_count = 1;
    regions[0].bytes = 8; // A byte allowlist cannot attenuate a mapped page.
    assert(!valid_policy(policy));
    regions[0].bytes = 0;
    assert(!valid_policy(policy));
    regions[0].bytes = 4096;
    regions[0].bar = 6;
    assert(!valid_policy(policy));
    policy = edu::policy;
    policy.effects = nullptr;
    assert(!valid_policy(policy));
}

void ownership() {
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    assert(!claims.initialize(discovery, catalog));
    Lifecycle first({1, 1}), second({2, 1}), independent({3, 1});
    GroupLease a, b, c;
    auto scope = authority();
    auto limits = scope.limits;
    assert(claims.acquire(scope, 2, limits, provider, first, a) == AdmissionError::none);
    assert(reviewed == 6 && exposed == 2); // Unexposed multifunction sibling reviewed too.
    assert(claims.acquire(scope, 3, limits, provider, second, b) == AdmissionError::busy);
    auto other = authority(4);
    assert(claims.acquire(other, 4, limits, provider, first, b) == AdmissionError::invalid);
    assert(claims.acquire(other, 4, limits, provider, independent, c) == AdmissionError::none);
    assert(pci::reset_affects(discovery.inventory, 0, 3)); // Reset scope exceeds a's group.
    assert(!claims.release(a));
    assert(claims.revalidate(scope, provider, a) == AdmissionError::none);
    scope.limits.dma_access = device_read;
    assert(claims.revalidate(scope, provider, a) == AdmissionError::scope);
    assert(a.closed() && a.held() && first.phase() == Phase::revoking);
    scope = authority();
    assert(claims.revalidate(scope, provider, a) == AdmissionError::invalid);
    assert(claims.acquire(scope, 3, limits, provider, second, b) == AdmissionError::busy);
    retire_unpublished(claims, a, first);
    assert(claims.acquire(scope, 3, limits, provider, second, b) == AdmissionError::none);
    retire_unpublished(claims, b, second);
    retire_unpublished(claims, c, independent);
}

void refusal() {
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    Lifecycle life({4, 1});
    GroupLease lease;
    auto scope = authority();
    auto limits = scope.limits;
    scope.epoch++;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::stale);
    scope = authority(4);
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::scope);
    scope = authority();
    assert(claims.acquire(scope, 0, limits, provider, life, lease) == AdmissionError::invalid);
    assert(claims.acquire(scope, UINT64_MAX, limits, provider, life, lease) ==
           AdmissionError::invalid);
    scope.manager = 0;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::invalid);
    scope = authority();
    limits.dma_bytes += 4096;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::scope);
    limits = scope.limits;
    rejected = 3;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::protection);
    assert(!lease.held());
    rejected = 0;
    split_unit = 3;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::unsupported);
    split_unit = 0;
    // Mutations here simulate malformed/stale inputs; real published snapshots are immutable.
    catalog.records[2].obligations |= pci::unsupported_extension;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::unsupported);
    catalog.records[2].obligations &= ~pci::unsupported_extension;
    catalog.records[2].obligations |= 1u << 31;
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::unsupported);
    catalog.records[2].obligations &= ~(1u << 31);
    assert(claims.acquire(scope, 2, limits, provider, life, lease) == AdmissionError::none);
    engine_epoch++;
    assert(claims.revalidate(scope, provider, lease) == AdmissionError::stale);
    assert(lease.held() && lease.closed());
    retire_unpublished(claims, lease, life);
}

void retirement() {
    Lifecycle life({5, 1});
    GroupLease lease;
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    auto scope = authority();
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) == AdmissionError::none);
    Pending operation;
    assert(life.enroll(operation, Work::setup));
    assert(life.publish_hardware(operation));
    assert(claims.close(lease));
    assert(!claims.release(lease));
    assert(!life.record_retirement(life.stamp(), hardware_retirement | device_reusable));
    assert(life.finish(operation));
    assert(life.record_retirement(life.stamp(), hardware_retirement));
    assert(life.retire(life.stamp()) && life.reclaimable() && !life.reusable());
    assert(!claims.release(lease)); // Safe backing is not safe device regrant.
    Lifecycle other({5, 1});        // Equal numeric stamp cannot substitute another lifecycle.
    Stamp stamp;
    assert(other.revoke(stamp));
    assert(other.record_retirement(stamp, software_retirement) && other.retire(stamp));
    assert(!claims.release(lease));
    // The intentionally retained record and its owner must outlive the registry.
}

void lost_member_evidence() {
    GroupClaims claims, unrelated;
    assert(claims.initialize(discovery, catalog));
    Lifecycle life({10, 1});
    GroupLease lease;
    auto scope = authority();
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) == AdmissionError::none);
    assert(!unrelated.close(lease) && !unrelated.release(lease));
    rejected = 3; // A previously handed-over blocked sibling loses its proof.
    assert(claims.revalidate(scope, provider, lease) == AdmissionError::protection);
    assert(lease.held() && lease.closed() && life.phase() == Phase::revoking);
    rejected = 0;
    assert(claims.revalidate(scope, provider, lease) == AdmissionError::invalid);
    retire_unpublished(claims, lease, life);
}

void successful_retirement() {
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    Lifecycle life({6, 1});
    GroupLease lease;
    auto scope = authority();
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) == AdmissionError::none);
    Pending operation;
    assert(life.enroll(operation, Work::setup) && life.publish_hardware(operation));
    assert(life.finish(operation));
    assert(claims.close(lease));
    assert(life.record_retirement(life.stamp(), hardware_retirement | device_reusable));
    assert(life.retire(life.stamp()));
    catalog.epoch++; // Old ownership can retire even after admission becomes stale.
    assert(claims.release(lease));
    catalog.epoch--;
}

void quarantine_recovery() {
    Lifecycle life({8, 1}), contender({9, 1});
    GroupLease lease, blocked;
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    auto scope = authority();
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) == AdmissionError::none);
    Pending operation;
    assert(life.enroll(operation, Work::setup) && life.publish_hardware(operation));
    assert(life.finish(operation));
    assert(claims.close(lease));
    assert(life.record_retirement(life.stamp(), software_retirement | requesters_blocked));
    assert(life.quarantine(life.stamp()));
    assert(!claims.release(lease));
    assert(claims.acquire(scope, 3, scope.limits, provider, contender, blocked) ==
           AdmissionError::busy);
    const auto old = life.stamp();
    Stamp recovery;
    assert(life.recover(recovery) && recovery.serial != old.serial);
    assert(!life.record_retirement(old, hardware_retirement | device_reusable));
    assert(life.record_retirement(recovery, hardware_retirement | device_reusable));
    assert(life.retire(recovery) && claims.release(lease));
    assert(claims.acquire(scope, 3, scope.limits, provider, contender, blocked) ==
           AdmissionError::none);
    retire_unpublished(claims, blocked, contender);
}

void malformed_catalog() {
    auto count = catalog.count;
    catalog.count = catalog.records.size + 1;
    GroupClaims oversized;
    assert(!oversized.initialize(discovery, catalog));
    catalog.count = count;
    assert(!oversized.initialize(discovery, catalog)); // Failed init cannot silently restart.
    auto group = catalog.records[1].group;
    catalog.records[1].group = UINT16_MAX;
    GroupClaims invalid_group;
    assert(!invalid_group.initialize(discovery, catalog));
    catalog.records[1].group = group;
}

void merged_fixture() {
    acs = 0;
    assert(pci::build_catalog(discovery, {nullptr, config_read, 4096}, 8, catalog));
    assert(catalog.groups == 1);
    GroupClaims claims;
    assert(claims.initialize(discovery, catalog));
    GroupLease lease;
    Lifecycle life({7, 1});
    auto scope = authority();
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) ==
           AdmissionError::protection);
    assert(!lease.held()); // Kernel-owned bridge cannot disappear from the lease set.
    discovery.state = pci::DiscoveryState::partial;
    GroupClaims partial;
    assert(!partial.initialize(discovery, catalog));
    assert(claims.acquire(scope, 2, scope.limits, provider, life, lease) == AdmissionError::stale);
}
}

int main() {
    // Revision 0x15 is shared by an extended family; admission needs a second
    // trusted silicon check before reset, independently of the PCI policy match.
    const auto& rtl = nic::rtl8169_policy;
    assert(valid_policy(rtl));
    pci::Function realtek{};
    realtek.vendor = 0x10ec;
    realtek.device_id = 0x8168;
    realtek.class_revision = 0x02000015;
    assert(matches(rtl, realtek));
    realtek.class_revision = 0x02000016;
    assert(!matches(rtl, realtek));
    realtek.class_revision = 0x02000014;
    assert(!matches(rtl, realtek));
    using namespace tunix::rtl8169;
    assert(supported_xid(0x54100000));
    assert(!supported_xid(0x54000000) && !supported_xid(0x6c000000));
    assert(!supported_xid(UINT32_MAX) && !supported_xid(0));
    assert(rtl.regions[0].bar == 2 && rtl.regions[0].offset == 0 && rtl.regions[0].bytes == 4096 &&
           rtl.limits.dma_bytes == tunix::rtl8169::arena_bytes);
    auto excessive = rtl.limits;
    excessive.iova.end += 4096;
    assert(!within(excessive, rtl.limits));
    excessive = rtl.limits;
    ++excessive.irq_routes;
    assert(!within(excessive, rtl.limits));
    setup();
    policies();
    ownership();
    refusal();
    retirement();
    lost_member_evidence();
    successful_retirement();
    quarantine_recovery();
    malformed_catalog();
    merged_fixture();
    std::puts(
        "PASS: device policy attenuation, whole-group leases, revalidation and retained reuse gates");
}
