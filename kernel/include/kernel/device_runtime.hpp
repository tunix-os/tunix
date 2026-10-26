#pragma once
#include <kernel/iommu.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::device {
bool initialize_lab(iommu::Engine* const[2], iommu::Domain*, const acpi::Ecam&,
                    const pci::Function* const[2], const memory::DeviceMapping*);
bool bootstrap(user::Process&);
// Trusted controlled-launch adapter. Publishes only an operating FD into an
// unpublished authorized process; no manager or transferable claim ticket.
long service_grant(user::Process&, uint64_t policy);
void owner_lost(user::Process&);  // Nonblocking latch; call before destroying files/space.
void exec_detach(user::Process&); // Retire CPU aliases before committing a new image.
bool may_fork(const user::Process&);
}
