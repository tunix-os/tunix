// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/service_image.hpp>
#include <kernel/device_admission.hpp>

namespace kernel::service_policy {
using service_image::Role;

// Kernel-owned immutable control-plane metadata, not a userspace manifest or a
// grant. ABI 1 adds only scoped service launch, device eligibility and exact
// protected endpoint permissions. No delegation or arbitrary privileged syscall
// bitmap. Ordinary private scopes retain their existing descriptor authority.
enum EndpointRight : uint8_t { publish = 1, connect = 2 };

struct EndpointRule {
    char name[64]{};
    uint32_t protocol_version = 0;
    uint8_t rights = 0;
};

struct DeviceRule {
    const device::DevicePolicy* policy = nullptr;
    device::DeviceLimits limits{};
};

// Additional authority resources only; these do not replace task/UID, VM, FD or
// IPC quotas. Counts include reservations and retained/quarantined objects until
// proven reclaimed. Device reuse and release of these charges are separate gates.
struct Budget {
    uint64_t device_grants = 0, dma_bytes = 0, dma_objects = 0, irq_routes = 0, publications = 0;
};

struct Profile {
    Role role = Role::none;
    uint32_t abi = 0;
    uint32_t instances = 0; // Includes preparing and retired-but-held instances.
    Budget per_instance{}, total{};
    const Role* launches = nullptr;
    size_t launch_count = 0;
    const DeviceRule* devices = nullptr;
    size_t device_count = 0;
    const EndpointRule* endpoints = nullptr;
    size_t endpoint_count = 0;
};

// Fixed kernel startup contract, never accepted as a user manifest. All roles
// use the same descriptor layout; device policy selects a reviewed provider.
struct Launch {
    Role role;
    uint32_t uid, gid, umask;
    char executable[64], bootstrap[32], device_entry[32], endpoint[64];
    uint64_t device_policy;
};

const Launch* launch(Role);
bool valid_launch(const Profile&, const Launch&);

// Stable kernel spans only. Validation never dereferences untrusted user memory.
// Tables must pass whole-registry validation before their queries are consumed.
bool valid_registry(const Profile*, size_t count);
bool validate_compiled();
const Profile* lookup(Role);
bool may_launch(const Profile&, Role target);
const DeviceRule* eligible_device(const Profile&, uint64_t policy_id,
                                  const device::DeviceLimits& requested);
bool may_use_endpoint(const Profile&, const EndpointRule& requested);

// Pure admission arithmetic, no reservation/publication or implicit locking.
// The live authority owner must serialize check+charge at BOTH scopes and
// keep charges through rollback/retirement. Zero ceilings mean deny, not unlimited.
bool fits(const Budget& used, const Budget& addition, const Budget& ceiling);
bool instance_fits(uint32_t retained, const Profile&);
}
