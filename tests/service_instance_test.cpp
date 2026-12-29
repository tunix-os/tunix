// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_instance.hpp>
#include <cassert>
#include <cstdio>

using namespace kernel::service_instance;

namespace {
void render_reservation_growth() {
    Ledger ledger;
    Lease gpu, other;
    Charge reservation, extra;
    const auto ceiling = kernel::service_policy::lookup(Role::gpu_driver)->per_instance.dma_bytes;
    assert(ledger.prepare_devices(1, 2, {.display = 1}));
    assert(ledger.reserve(gpu, Role::gpu_driver, 1, 1));
    assert(ledger.reserve(other, Role::gpu_driver, 2, 1));
    assert(ledger.activate(gpu, 1, 1) && ledger.activate(other, 2, 1));
    assert(ledger.charge(gpu, 1, 1, {.dma_bytes = 4096}, reservation));
    assert(!ledger.resize_dma(other, 2, 1, reservation, 8192));
    assert(!ledger.resize_dma(gpu, 1, 2, reservation, 8192));
    assert(!ledger.resize_dma(gpu, 1, 1, reservation, 0));
    assert(!ledger.resize_dma(gpu, 1, 1, reservation, UINT64_MAX));
    assert(ledger.resize_dma(gpu, 1, 1, reservation, ceiling));
    assert(!ledger.charge(gpu, 1, 1, {.dma_bytes = 1}, extra));
    assert(ledger.resize_dma(gpu, 1, 1, reservation, ceiling - 8192));
    assert(ledger.charge(gpu, 1, 1, {.dma_bytes = 8192}, extra));
    ledger.revoke(gpu);
    assert(!ledger.resize_dma(gpu, 1, 1, reservation, 4096));
    assert(!ledger.reclaim(gpu));
    assert(ledger.release(extra) && ledger.release(reservation));
    ledger.revoke(other);
    assert(ledger.reclaim(gpu) && ledger.reclaim(other));
}

void device_partitions() {
    Ledger ledger, foreign;
    assert(!ledger.prepare_devices(1, 2, {.network = 2, .display = 1}));
    assert(ledger.prepare_devices(1, 64, {.network = 3, .display = 1, .audio = 2}));
    Lease audio[5];
    for (unsigned i = 0; i < 4; ++i)
        assert(ledger.reserve(audio[i], Role::audio_driver, i + 80, 1));
    assert(!ledger.reserve(audio[4], Role::audio_driver, 84, 1));
    for (unsigned i = 0; i < 4; ++i)
        assert(ledger.reclaim(audio[i]));
    Lease gpu[3];
    assert(ledger.reserve(gpu[0], Role::gpu_driver, 100, 1));
    assert(ledger.reserve(gpu[1], Role::gpu_driver, 101, 1));
    assert(!ledger.reserve(gpu[2], Role::gpu_driver, 102, 1));
    assert(ledger.reclaim(gpu[1]) && ledger.reclaim(gpu[0]));
    Lease old_a, new_a, old_b, new_b;
    Charge a1, a2, b1, b2;
    constexpr DeviceIdentity a{1, 10}, b{1, 11};
    const kernel::service_policy::Budget bundle{1, 32768, 1, 1, 0};
    Lease* leases[]{&old_a, &new_a, &old_b, &new_b};
    for (unsigned i = 0; i < 4; ++i) {
        assert(ledger.reserve(*leases[i], Role::nic_driver, i + 1, 1));
        assert(ledger.activate(*leases[i], i + 1, 1));
    }
    assert(!ledger.charge_device(old_a, 1, 1, {}, bundle, a1));
    assert(!ledger.charge_device(old_a, 1, 1, {1, 0}, bundle, a1));
    assert(!ledger.charge_device(old_a, 1, 2, a, bundle, a1));
    assert(!foreign.charge_device(old_a, 1, 1, a, bundle, a1));
    auto oversized = bundle;
    oversized.dma_bytes = UINT64_MAX;
    assert(!ledger.charge_device(old_a, 1, 1, a, oversized, a1));
    assert(ledger.device(old_a).empty());
    assert(ledger.charge_device(old_a, 1, 1, a, bundle, a1));
    assert(ledger.device(old_a) == a && foreign.device(old_a).empty());
    assert(!ledger.charge_device(old_a, 1, 1, b, bundle, b1));
    ledger.revoke(old_a);
    assert(!ledger.reclaim(old_a)); // Quarantined resource and process both retained.
    assert(ledger.charge_device(new_a, 2, 1, a, bundle, a2));
    assert(ledger.charge_device(old_b, 3, 1, b, bundle, b1));
    assert(ledger.release(a1));
    assert(ledger.device(old_a) == a); // Grant release is not process reclamation.
    assert(!ledger.charge_device(new_b, 4, 1, a, bundle, b2));
    assert(ledger.device(new_b).empty()); // Failed partition admission is transactional.
    assert(ledger.charge_device(new_b, 4, 1, b, bundle, b2));
    assert(ledger.reclaim(old_a) && ledger.device(old_a).empty());
    // Final process reclamation alone makes A's retained slot reusable.
    assert(ledger.reserve(old_a, Role::nic_driver, 5, 1));
    assert(ledger.activate(old_a, 5, 1));
    assert(ledger.charge_device(old_a, 5, 1, a, bundle, a1));
    assert(ledger.release(a1) && ledger.release(a2) && ledger.release(b1) && ledger.release(b2));
    for (auto* lease : leases) {
        ledger.revoke(*lease);
        assert(ledger.reclaim(*lease));
    }
    Lease scaled[7];
    Charge charges[6];
    for (unsigned i = 0; i < 6; ++i) {
        assert(ledger.reserve(scaled[i], Role::nic_driver, i + 6, 1));
        assert(ledger.activate(scaled[i], i + 6, 1));
        if (!i) {
            assert(!ledger.charge_device(scaled[i], 6, 1, {2, 64}, bundle, charges[i]));
            assert(!ledger.charge_device(scaled[i], 6, 1, {1, 65}, bundle, charges[i]));
        }
        assert(ledger.charge_device(scaled[i], i + 6, 1, {1, 64 - i / 2}, bundle, charges[i]));
    }
    assert(!ledger.reserve(scaled[6], Role::nic_driver, 12, 1));
    for (unsigned i = 0; i < 6; ++i) {
        ledger.revoke(scaled[i]);
        assert(ledger.release(charges[i]) && ledger.reclaim(scaled[i]));
    }
}
}

int main() {
    render_reservation_growth();
    device_partitions();
    Ledger ledger, foreign;
    Lease init, first, second, third;
    assert(!ledger.reserve(init, Role::none, 1, 1));
    assert(!ledger.reserve(init, Role(kernel::service_image::role_count + 1), 1, 1));
    assert(!ledger.reserve(init, Role::init, 0, 1));
    assert(!ledger.reserve(init, Role::init, 1, 0));
    assert(ledger.reserve(init, Role::init, 1, 1));
    assert(!ledger.reserve(init, Role::init, 1, 1));
    assert(!ledger.reserve(third, Role::init, 2, 1));
    assert(ledger.role(init, 1, 1) == Role::none);
    assert(!foreign.activate(init, 1, 1) && !foreign.reclaim(init));
    assert(!ledger.activate(init, 2, 1) && !ledger.activate(init, 1, 2));
    assert(ledger.activate(init, 1, 1));
    assert(!ledger.activate(init, 1, 1) && !ledger.reclaim(init));
    assert(ledger.role(init, 1, 1) == Role::init);
    assert(ledger.role(init, 2, 1) == Role::none);
    assert(ledger.role(init, 1, 2) == Role::none);
    assert(foreign.role(init, 1, 1) == Role::none);
    foreign.revoke(init);
    assert(ledger.role(init, 1, 1) == Role::init);

    for (uint64_t round = 1; round != 4096; ++round) {
        assert(ledger.reserve(first, Role::edu_driver, 10, round));
        assert(ledger.reserve(second, Role::edu_driver, 11, round));
        assert(!ledger.reserve(third, Role::edu_driver, 12, round));
        assert(ledger.activate(first, 10, round));
        ledger.revoke(first);
        assert(ledger.role(first, 10, round) == Role::none);
        assert(!ledger.activate(first, 10, round));
        assert(!ledger.reserve(third, Role::edu_driver, 12, round));
        // Preparation rollback and closed active-instance reclamation are
        // distinct paths, and neither can release another ledger's charge.
        assert(ledger.reclaim(second));
        assert(ledger.reserve(third, Role::edu_driver, 12, round));
        assert(ledger.reclaim(first));
        assert(ledger.reclaim(first));
        ledger.revoke(third);
        assert(!ledger.activate(third, 12, round));
        assert(ledger.reclaim(third));
    }
    Charge a, b, extra;
    const kernel::service_policy::Budget bundle{1, 8192, 1, 1, 0};
    // Software terminal authority has its own singleton slot, independent of
    // init/hardware roles, and confers no device budget. Revocation retains that
    // slot until actual reclamation, just like the hardware service lifecycle.
    Lease terminal, replacement;
    assert(ledger.reserve(terminal, Role::terminal, 20, 1));
    assert(!ledger.reserve(replacement, Role::terminal, 21, 1));
    assert(ledger.activate(terminal, 20, 1));
    assert(ledger.role(terminal, 20, 1) == Role::terminal);
    assert(!ledger.charge(terminal, 20, 1, bundle, extra));
    ledger.revoke(terminal);
    assert(!ledger.reserve(replacement, Role::terminal, 21, 1));
    assert(ledger.reclaim(terminal));
    assert(ledger.reserve(replacement, Role::terminal, 21, 1));
    assert(ledger.reclaim(replacement));
    assert(!ledger.charge(init, 1, 1, bundle, extra));
    assert(ledger.reserve(first, Role::edu_driver, 10, 1));
    assert(ledger.reserve(second, Role::edu_driver, 11, 1));
    assert(!ledger.charge(first, 10, 1, bundle, a));
    assert(ledger.activate(first, 10, 1) && ledger.activate(second, 11, 1));
    assert(!ledger.charge(first, 10, 2, bundle, a));
    assert(!ledger.charge(first, 10, 1, {}, a));
    assert(ledger.charge(first, 10, 1, bundle, a));
    assert(!ledger.charge(first, 10, 1, bundle, extra));
    assert(ledger.charge(second, 11, 1, bundle, b));
    assert(!ledger.charge(second, 11, 1, bundle, a));
    ledger.revoke(first);
    assert(!ledger.reclaim(first)); // CPU/role loss does not release quarantined backing.
    assert(!ledger.reserve(third, Role::edu_driver, 12, 1));
    assert(!foreign.release(a));
    assert(ledger.release(a) && ledger.release(a));
    assert(ledger.reclaim(first));
    assert(ledger.reserve(third, Role::edu_driver, 12, 1));
    assert(ledger.activate(third, 12, 1));
    auto oversized = bundle;
    oversized.dma_bytes = UINT64_MAX;
    assert(!ledger.charge(third, 12, 1, oversized, extra));
    assert(ledger.charge(third, 12, 1, bundle, extra));
    ledger.revoke(second);
    ledger.revoke(third);
    assert(!ledger.reclaim(second) && !ledger.reclaim(third));
    assert(ledger.release(b) && ledger.release(extra));
    assert(ledger.reclaim(second) && ledger.reclaim(third));
    // Published views charge VFS memory and mount budgets. The role ledger
    // accounts provider instances through revocation and final reclamation.
    Lease provider, next_provider, refused_provider;
    Charge refused_grant;
    assert(ledger.reserve(provider, Role::compatibility, 30, 1));
    assert(ledger.activate(provider, 30, 1));
    assert(!ledger.charge(provider, 30, 1, bundle, refused_grant));
    ledger.revoke(provider);
    assert(ledger.reserve(next_provider, Role::compatibility, 31, 1));
    assert(ledger.activate(next_provider, 31, 1));
    assert(!ledger.reserve(refused_provider, Role::compatibility, 32, 1));
    assert(ledger.reclaim(provider));
    ledger.revoke(next_provider);
    assert(ledger.reclaim(next_provider));
    ledger.revoke(init);
    assert(ledger.role(init, 1, 1) == Role::none);
    assert(!ledger.reserve(first, Role::init, 2, 1));
    assert(ledger.reclaim(init));
    assert(ledger.reserve(first, Role::init, UINT64_MAX, UINT64_MAX));
    assert(ledger.activate(first, UINT64_MAX, UINT64_MAX));
    assert(ledger.role(first, 1, 1) == Role::none);
    ledger.revoke(first);
    assert(ledger.reclaim(first));
    puts("service-instance: preparation, binding, revocation and retained-slot accounting passed");
}
