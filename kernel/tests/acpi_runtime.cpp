// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_runtime.hpp>
#include <kernel/acpi.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>
#if TUNIX_ACPI_NAMESPACE
#include <uacpi/kernel_api.h>
#include <uacpi/notify.h>
#include <uacpi/namespace.h>
#endif

namespace kernel::acpi {
bool runtime_memory_self_test() {
    const auto physical = platform().facs_address;
    uint8_t header[8];
    const auto& boot = memory::boot_information();
    if (!physical || !memory::copy_firmware(boot, {physical}, header, sizeof(header)) ||
        header[0] != 'F' || header[1] != 'A' || header[2] != 'C' || header[3] != 'S') {
        return false;
    }
    const auto page = physical & ~uint64_t(4095);
    memory::FirmwareMemory policy;
    if (!boot.firmware_memory({page, page + 4096}, policy) || !policy.writable) {
        return false;
    }
    auto first = memory::map_firmware({page}, 1);
    auto second = memory::map_firmware({page}, 1);
    // Explicit read-only aliases must retain the same cache type and physical
    // backing while clearing the actual leaf's write bit, not merely trusting
    // the AML access checker to refuse stores.
    auto read_only = memory::map_firmware({page}, 1, memory::FirmwareAccess::read_only);
    const memory::DeviceMapping mappings[]{first, second, read_only};
    bool ok = first.base && second.base && read_only.base && first.base != second.base &&
              read_only.base != first.base && read_only.base != second.base;
    for (auto mapping : mappings) {
        if (!mapping.base) {
            continue;
        }
        memory::Mapping leaf;
        ok &= memory::query({reinterpret_cast<uintptr_t>(mapping.base)}, leaf) &&
              leaf.physical.value == page && !leaf.executable &&
              leaf.access == (mapping.base == read_only.base ? memory::Access::read_only
                                                             : memory::Access::read_write) &&
              (leaf.cache == memory::Cache::write_back) == policy.write_back;
        const auto* bytes = static_cast<const volatile uint8_t*>(mapping.base) + (physical & 4095);
        for (unsigned i = 0; i < sizeof(header) && (physical & 4095) + i < 4096; ++i) {
            ok &= bytes[i] == header[i];
        }
    }
#if TUNIX_ACPI_NAMESPACE
    // The interpreter callback must expose the FACS itself, not a heap copy.
    auto* facs = uacpi_kernel_map(physical, 64);
    if (facs == UACPI_MAP_FAILED) {
        ok = false;
    } else {
        memory::Mapping leaf;
        ok &= memory::query({reinterpret_cast<uintptr_t>(facs)}, leaf) &&
              leaf.physical.value == physical;
        uacpi_kernel_unmap(facs, 64);
    }
#endif
    if (policy.write_back) {
        auto wrong_cache = memory::map_device({page}, 1);
        ok &= !wrong_cache.base;
        if (wrong_cache.base && !memory::unmap_device(wrong_cache)) {
            debug::panic("acpi-test", "conflicting alias retirement failed");
        }
    }
    for (auto mapping : mappings) {
        if (mapping.base && !memory::unmap_device(mapping)) {
            debug::panic("acpi-test", "firmware mapping retirement failed");
        }
    }
    if (TUNIX_ACPI_HARDWARE) {
        uint64_t value;

        // Injected AML/PCI device fixtures only; no production platform checks.
        const struct {
            const char* path;
            uint64_t expected;
        } cases[]{{"\\_SB_.PCI0.TDEV.RINI", 0x1234},
                  {"\\_SB_.PCI0.TDEV.RDID", 0x00051b36u},
                  {"\\_SB_.PCI0.TDEV.MTST", 1},
                  {"\\_SB_.PCI0.TDEV.ITST", 1}};

        for (const auto& test : cases) {
            if (!evaluate_integer(test.path, value) || value != test.expected) {
                KLOG(error, "acpi-test", "operation-region fixture %s failed", test.path);
                return false;
            }
        }
        if (device::reserve_ownership({device::SpaceKind::io, 0}, {0x520, 0x528}, 999)) {
            return false;
        }
        KLOG(info, "acpi", "firmware _CID/_CRS reservation conflict passed");
        uacpi_namespace_node* node = nullptr;
        uint64_t notifications = 0;
        auto notify = [](void* context, uacpi_namespace_node*, uacpi_u64 event) -> uacpi_status {
            if (event != 0x80) {
                return UACPI_STATUS_INVALID_ARGUMENT;
            }
            __atomic_add_fetch(static_cast<uint64_t*>(context), uint64_t(1), __ATOMIC_RELEASE);
            return UACPI_STATUS_OK;
        };
        if (uacpi_namespace_node_find(nullptr, "\\_SB_.PCI0.TDEV", &node) != UACPI_STATUS_OK ||
            uacpi_install_notify_handler(node, notify, &notifications) != UACPI_STATUS_OK) {
            return false;
        }
        bool notified = evaluate_integer("\\_SB_.PCI0.TDEV.NTFY", value) && value == 1;
        notified &= uacpi_kernel_wait_for_work_completion() == UACPI_STATUS_OK;
        notified &= __atomic_load_n(&notifications, __ATOMIC_ACQUIRE) == 1;
        if (uacpi_uninstall_notify_handler(node, notify) != UACPI_STATUS_OK) {
            debug::panic("acpi-test", "Notify callback retirement failed");
        }
        notified &= evaluate_integer("\\_SB_.PCI0.TDEV.NTFY", value) && value == 1;
        notified &= uacpi_kernel_wait_for_work_completion() == UACPI_STATUS_OK;
        notified &= __atomic_load_n(&notifications, __ATOMIC_ACQUIRE) == 1;
        if (!notified) {
            return false;
        }
        KLOG(info, "acpi", "Notify dispatch/drain/handler retirement passed");
        KLOG(info, "acpi", "AML PCIConfig/MMIO/PIO live access passed");
    }
    if (ok) {
        KLOG(info, "acpi", "live firmware mapping/cache/retirement passed");
    }
    return ok;
}
}
