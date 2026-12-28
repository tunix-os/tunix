// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu.hpp>
#include <kernel/service_device_identity.hpp>
#include <kernel/service_policy.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::device {
bool initialize(iommu::Engine* const*, iommu::Domain*, const acpi::IoFirmware&,
                const pci::Function* const*, const memory::DeviceMapping*, size_t count);
bool owns_engine(const iommu::Engine&);
bool initialize_lab(iommu::Engine* const[2], iommu::Domain*, const acpi::IoFirmware&,
                    const pci::Function* const[2], const memory::DeviceMapping*);
bool bootstrap(user::Process&);
/// Only an active render-capable grant can publish the public render listener.
bool may_publish_render(const user::Process&);
// Trusted controlled-launch adapter. Publishes only an operating FD into an
// unpublished authorized process; no manager or transferable claim ticket.
long service_device_count(const service_policy::Profile&);
long select_driver(const service_policy::Profile&, service_instance::DeviceIdentity&,
                   service_policy::Launch&, unsigned ordinal = 0);
long service_grant(user::Process&, const service_policy::Profile&, service_instance::DeviceIdentity,
                   const char* executable);
void owner_lost(user::Process&);  // Nonblocking latch; call before destroying files/space.
void exec_detach(user::Process&); // Retire CPU aliases before committing a new image.
bool may_fork(const user::Process&);
}
