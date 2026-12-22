// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::pci {
// Boot-thread-owned mapping cache; release before publishing discovery completion.
bool legacy_available();
bool legacy_read(void*, Address, uint16_t, unsigned, uint32_t&);
bool legacy_firmware_write(Address, uint16_t, unsigned, uint32_t);
bool configuration_routes_valid();

struct EcamTransport {
    const acpi::Ecam* allocations;
    size_t count;

    constexpr explicit EcamTransport(const acpi::Ecam& allocation)
        : allocations(&allocation), count(1) {}

    constexpr EcamTransport(const acpi::Ecam* entries, size_t length)
        : allocations(entries), count(length) {}

    memory::DeviceMapping mapping{};
    uint64_t page = UINT64_MAX;

    bool release() {
        if (mapping.base && !memory::unmap_device(mapping)) {
            return false;
        }
        mapping = {};
        page = UINT64_MAX;
        return true;
    }

    static bool read(void* context, Address a, uint16_t offset, unsigned width, uint32_t& value) {
        auto& self = *static_cast<EcamTransport*>(context);
        uint64_t physical;
        const auto* allocation = ecam_for_bus(self.allocations, self.count, a.segment, a.bus);
        if (!allocation || !ecam_address(*allocation, a, offset, width, physical)) {
            return false;
        }
        const uint64_t page = physical & ~4095ull;
        if (page != self.page) {
            if (!self.release()) {
                return false;
            }
            self.mapping = memory::map_device({page}, 1);
            if (!self.mapping.base) {
                return false;
            }
            self.page = page;
        }
        // One ordinary thread owns this mapping cache. Never hold a spinlock
        // over map/unmap; their page-table retirement may service remote CPUs.
        const auto address = reinterpret_cast<uintptr_t>(self.mapping.base) + (physical & 4095);
        asm volatile("" : : : "memory");
        if (width == 1) {
            value = *reinterpret_cast<const volatile uint8_t*>(address);
        } else if (width == 2) {
            value = *reinterpret_cast<const volatile uint16_t*>(address);
        } else {
            value = *reinterpret_cast<const volatile uint32_t*>(address);
        }
        asm volatile("" : : : "memory");
        return true;
    }
};

}
