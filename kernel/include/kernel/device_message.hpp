// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::device {
/** Kernel-only message destination registers. This borrows stable, reviewed PCI
 * config/table mappings; it owns neither an IRQ route nor an IOMMU completion.
 * Callers serialize on the device's IRQ-exclusion gate. Program only after the
 * source-validated remapping transaction completes; unmap only after IRQ retire.
 * MSI-X enrollment requires the entire function disabled/masked and masks every
 * table entry before choosing one. Table/PBA pages must never reach userspace.
 */
class MessageRegisters {
    volatile uint16_t* control_{};
    volatile uint32_t* address_{};
    volatile uint16_t* msi_data_{};
    volatile uint32_t* msix_data_{};
    volatile uint32_t* vector_control_{};
    bool programmed_{};

public:
    bool initialize_msi(volatile uint16_t* control, volatile uint32_t* address,
                        volatile uint16_t* data) {
        if (control_ || !control || !address || !data ||
            (reinterpret_cast<uintptr_t>(control) & 1) ||
            (reinterpret_cast<uintptr_t>(address) & 3) || (reinterpret_cast<uintptr_t>(data) & 1) ||
            !(*control & 128) || (*control & 1))
            return false;
        control_ = control;
        address_ = address;
        msi_data_ = data;
        return true;
    }

    bool initialize_msix(volatile uint16_t* control, volatile uint32_t* table, unsigned entries,
                         unsigned selected) {
        if (control_ || !control || !table || (reinterpret_cast<uintptr_t>(control) & 1) ||
            (reinterpret_cast<uintptr_t>(table) & 3) || !entries || entries > 2048 ||
            selected >= entries || unsigned((*control & 0x7ff) + 1) != entries ||
            ((*control & 0xc000) == 0x8000))
            return false;
        // Keep the whole function masked while establishing the initial table.
        *control = *control | 0x4000;
        for (unsigned i = 0; i < entries; ++i)
            table[4 * i + 3] = table[4 * i + 3] | 1;
        (void)table[4 * (entries - 1) + 3];
        control_ = control;
        address_ = table + 4 * selected;
        msix_data_ = address_ + 2;
        vector_control_ = address_ + 3;
        return true;
    }

    bool masked() const {
        return !control_ ||
               (vector_control_ ? bool(*vector_control_ & 1) || (*control_ & 0xc000) != 0x8000
                                : !(*control_ & 1));
    }

    /** Throttle a live queue without disabling MSI-X for the function. The
     * caller owns the active route and serializes this with retirement. */
    bool pause_vector(bool paused) {
        if (!vector_control_ || !programmed_)
            return false;
        *vector_control_ = (*vector_control_ & ~1u) | unsigned(paused);
        return bool(*vector_control_ & 1) == paused;
    }

    void mask() {
        if (!control_)
            return;
        if (vector_control_) {
            *vector_control_ = *vector_control_ | 1;
            *control_ = (*control_ | 0x4000) & ~0x8000u;
            (void)*control_;
        } else {
            *control_ = *control_ & ~1u;
            (void)*control_;
        }
    }

    /** No active destination rewrite. MSI data is 16-bit, MSI-X is 32-bit;
     * narrowing is checked before any write. Preserve read-only capability bits. */
    bool program(uint64_t address, uint32_t data) {
        if (!control_ || !masked() || (!vector_control_ && data > UINT16_MAX))
            return false;
        programmed_ = false;
        address_[0] = uint32_t(address);
        address_[1] = uint32_t(address >> 32);
        if (vector_control_)
            *msix_data_ = data;
        else {
            *msi_data_ = uint16_t(data);
            *control_ = *control_ & ~0x71u; // One message, still disabled.
        }
        programmed_ = address_[0] == uint32_t(address) && address_[1] == uint32_t(address >> 32) &&
                      (vector_control_ ? *msix_data_ == data : *msi_data_ == data);
        return programmed_;
    }

    bool arm() {
        if (!control_ || !programmed_)
            return false;
        if (vector_control_) {
            *control_ = (*control_ | 0x8000) & ~0x4000u;
            *vector_control_ = *vector_control_ & ~1u;
            (void)*vector_control_;
        } else {
            *control_ = *control_ | 1;
            (void)*control_;
        }
        return !masked();
    }
};
}
