#pragma once
#include <stdint.h>

namespace kernel::firmware {
struct FwCfg {
    void* context;
    void (*select)(void*, uint16_t);
    uint8_t (*read)(void*);
};

// Explicit launch assertion, not hardware attestation. Bounded read-only file
// protocol; rejects duplicates, wrong sizes, selectors and profile versions.
bool q35_iommu_profile(FwCfg);
bool q35_allocation_profile(FwCfg);
unsigned ahci_test_mode(FwCfg);
unsigned nvme_test_mode(FwCfg);
}
