#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device {
// Reviewed device operations beneath the shared grant/IOMMU/retirement owner.
// mask/arm/ack/pending run with IRQ exclusion and must remain nonblocking/GPR-only.
// quiescent is a nonblocking snapshot under group/unit admission locks.
// Drain/reset/readback run in thread context without group/unit submission locks.
/** Queue geometry discovered with bus mastering disabled and retained for the grant. */
struct QueueGeometry {
    unsigned pairs = 1;
    unsigned rx_depth = 0, tx_depth = 0;
    size_t pair_bytes = 0;
    struct {
        unsigned depth{}, doorbell{}, scanouts{};
        bool edid{};
        size_t arena_bytes{};
        uint32_t capsets{};
    } display{};
};

struct Provider {
    const DevicePolicy* policy;
    uint64_t register_bytes; ///< Complete claimed extent of the register BAR.
    unsigned kernel_pages;
    bool (*quiescent)(volatile uint32_t*);
    bool (*readback)(volatile uint32_t*);
    bool (*drain)(volatile uint32_t*);
    bool (*sanitize)(volatile uint32_t*, uint64_t provider_frame, const QueueGeometry&);
    void (*mask)(volatile uint32_t*);
    void (*arm)(volatile uint32_t*);
    void (*ack)(volatile uint32_t*);
    bool (*pending)(volatile uint32_t*);
    void (*clear)(
        volatile uint32_t*); // After CPU/IRQ retirement; may differ from IRQ acknowledgment.
    bool (*start_io)(volatile uint32_t*, uint64_t provider_frame, const QueueGeometry&);
    uint64_t (*identity)(volatile uint32_t*);
    uint8_t register_bar = 0; ///< Explicit reviewed BAR; never inferred from device class.
    bool register_wide = false, register_prefetch = false;
    bool message_msix = false; ///< One kernel-owned MSI-X route for the whole grant.

    unsigned private_dma_pages = 0; ///< Tail pages withheld from userspace CPU mappings.
    bool (*discover_queues)(volatile uint32_t*, QueueGeometry&) = nullptr; ///< Boot, default-deny.

    // A full device reset may already have removed every queue binding.
    // Such providers must stay reset until the next grant is activated.
    bool drain_clears_configuration = false;

    /** Decode only the policy-selected BAR shape. Acquisition still has to prove
     * the complete resource claim and config ownership before mapping it. */
    bool register_address(const pci::Function& function, uint64_t& output) const {
        if (register_bar >= 6 || (register_wide && register_bar == 5) || !register_bytes ||
            (register_bytes & 4095) || !kernel_pages ||
            uint64_t(kernel_pages) * 4096 > register_bytes)
            return false;
        const auto low = function.bars[register_bar];
        if ((low & 15) != unsigned((register_wide ? 4 : 0) | (register_prefetch ? 8 : 0)))
            return false;
        // A 64-bit BAR's upper word is never an independent register resource.
        for (unsigned i = 0; i < register_bar; ++i) {
            if (!(function.bars[i] & 1) && (function.bars[i] & 6) == 4) {
                if (i + 1 == register_bar)
                    return false;
                ++i;
            }
        }
        const uint64_t address =
            (low & ~15ull) | (register_wide ? uint64_t(function.bars[register_bar + 1]) << 32 : 0);
        if (!address || (address & 4095) || address > UINT64_MAX - register_bytes)
            return false;
        output = address;
        return true;
    }
};

const Provider* reviewed_provider(const pci::Function&);
}
