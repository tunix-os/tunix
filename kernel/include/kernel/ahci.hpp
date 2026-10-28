#pragma once
#include <kernel/iommu.hpp>
#include <kernel/block.hpp>

namespace kernel::ahci {
// Reviewed, isolated additional Q35 controller only. Firmware boot controller
// stays blocked. All storage objects and hardware-visible backing are boot-owned.
bool claim(size_t function, uint64_t registers);
bool enroll(iommu::Engine*, size_t, const iommu::TakeoverPlan&, pci::Config);
bool start();
bool owns_engine(const iommu::Engine&);
bool fault(iommu::Engine&, uint16_t requester);
void contain(iommu::Engine* = nullptr); // Bounded MMIO, IRQ-safe, retains all DMA.
size_t disks();
bool geometry(unsigned disk, block::Geometry&);

// Kernel buffers only. Submission copies writes into owned staging. Requests
// survive caller cancellation; release requires a terminal result. Reads copy
// from staging only on success, never expose the DMA arena to a caller.
struct Handle {
    unsigned disk = 0;
    block::Ticket ticket{};
};

block::Error submit(unsigned disk, const block::Request&, const void* write_data, Handle&);
bool cancel(Handle);
block::Error wait(Handle, void* read_data, size_t capacity);
bool release(Handle);

struct Statistics {
    uint64_t interrupts, submissions, retained_pages;
    uint32_t commands;
    bool failed, bus_master;
};

bool statistics(unsigned disk, Statistics&);
#if TUNIX_AHCI_TEST
void deny_staging(unsigned disk, bool deny);
bool inject_unmapped(unsigned disk, bool data);
#endif
void test();
}
