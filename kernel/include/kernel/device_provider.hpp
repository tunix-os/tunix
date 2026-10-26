#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device {
// Reviewed device operations beneath the shared grant/IOMMU/retirement owner.
// mask/arm/ack/pending run with IRQ exclusion and must remain nonblocking/GPR-only.
// quiescent is a nonblocking snapshot under group/unit admission locks.
// Drain/reset/readback run in thread context without group/unit submission locks.
struct Provider {
    const DevicePolicy* policy;
    uint64_t bar0_bytes;
    unsigned kernel_pages;
    bool (*quiescent)(volatile uint32_t*);
    bool (*readback)(volatile uint32_t*);
    bool (*drain)(volatile uint32_t*);
    bool (*sanitize)(volatile uint32_t*, uint64_t physical);
    void (*mask)(volatile uint32_t*);
    void (*arm)(volatile uint32_t*);
    void (*ack)(volatile uint32_t*);
    bool (*pending)(volatile uint32_t*);
    void (*clear)(
        volatile uint32_t*); // After CPU/IRQ retirement; may differ from IRQ acknowledgment.
    bool (*start_io)(volatile uint32_t*);
    uint64_t (*identity)(volatile uint32_t*);
};

const Provider* reviewed_provider(const pci::Function&);
}
