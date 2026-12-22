// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <new>
#include <kernel/console.hpp>
#include <kernel/cpu.hpp>
#include <kernel/debug.hpp>

namespace kernel::acpi {
namespace {
alignas(Platform) unsigned char storage[sizeof(Platform)];

// This boot-lifetime object also provides the empty view before ACPI discovery.
Platform& boot_platform() {
    static Platform* value = new (storage) Platform{};
    return *value;
}

bool ready;

bool copy(void*, uint64_t address, void* output, size_t bytes) {
    if (memory::copy_firmware(memory::boot_information(), {address}, output, bytes))
        return true;
    KLOG(error, "acpi", "rejected firmware read at %x", address);
    return false;
}

}

const Platform& platform() {
    return boot_platform();
}

// Publish platform state only after discovery and BSP membership checks.
// Parsed topology owns its heap records for the lifetime of the boot.
bool initialize() {
    if (ready)
        return true;
    const auto& boot = memory::boot_information();
    const auto& fb = boot.framebuffer();
    KLOG(info, "boot", "firmware=%s framebuffer=%x bytes=%u size=%ux%u pitch=%u bpp=%u",
         boot.efi() ? "UEFI" : "BIOS", fb.address, fb.bytes, uint64_t(fb.width),
         uint64_t(fb.height), uint64_t(fb.pitch), uint64_t(fb.bpp));
    auto& discovered = boot_platform();
    const auto error =
        discover(memory::boot_information().acpi_rsdp(), {nullptr, copy}, discovered);
    if (error != Error::none) {
        KLOG(error, "acpi", "discovery failed: %s", error_string(error));
        return false;
    }

    const auto& cpu = x86::current_cpu();
    bool found_bsp = false;
    for (size_t i = 0; i < discovered.processor_count; ++i)
        found_bsp |= discovered.processors[i].enabled &&
                     discovered.processors[i].apic_id == cpu.apic_id.value;
    if (!found_bsp || !cpu.capabilities.apic) {
        KLOG(error, "acpi", "bootstrap APIC missing or absent from enabled processors");
        return false;
    }
    KLOG(debug, "acpi", "%s CPUs=%u IOAPICs=%u overrides=%u NMIs=%u HPETs=%u PM-timer=%s",
         discovered.used_xsdt ? "XSDT" : "RSDT", uint64_t(discovered.processor_count),
         uint64_t(discovered.io_apic_count), uint64_t(discovered.override_count),
         uint64_t(discovered.nmi_count), uint64_t(discovered.hpet_count),
         discovered.pm_timer.address ? "yes" : "no");
    KLOG(info, "cpu", "%s APIC-ID=%u x2APIC=%s TSC-deadline=%s invariant-TSC=%s",
         cpu.capabilities.vendor, uint64_t(cpu.apic_id.value),
         cpu.capabilities.x2apic ? "available" : "absent",
         cpu.capabilities.tsc_deadline ? "available" : "absent",
         cpu.capabilities.invariant_tsc ? "yes" : "no");
    ready = true;
    return true;
}
}
