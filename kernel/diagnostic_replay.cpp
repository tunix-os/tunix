// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/diagnostic.hpp>
#include <kernel/diagnostic_log.hpp>
#include <kernel/display.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/acpi.hpp>
#include <kernel/pci.hpp>
#include <kernel/iommu_platform.hpp>
#include <kernel/smp.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::diagnostic {
extern BootLog transcript;

namespace {
// Freeze a bounded copy, not the producer: later error output still reaches
// the live transcript and fatal band. Replay never feeds its text back into it.
char page[2048];
char overview[2048];

void text(char*& out, const char* value) {
    while (*value)
        *out++ = *value++;
}

void number(char*& out, uint64_t value) {
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *out++ = digits[--count];
}

void hex(char*& out, uint64_t value) {
    text(out, "0x");
    for (unsigned i = 0; i < 16; ++i)
        *out++ = "0123456789abcdef"[(value >> (60 - 4 * i)) & 15];
}

void hardware_overview() {
    // Use already-published boot evidence only. Reporting does not probe BARs,
    // map controller registers, execute AML or authorize device ownership.
    const auto& boot = memory::boot_information();
    const auto& firmware = acpi::platform();
    const auto& cpu = x86::cpu_at({0});
    const auto& caps = cpu.capabilities;
    const auto& pci = pci::platform_discovery();
    auto* out = overview;
    text(out, "Firmware: ");
    text(out, boot.efi() ? "UEFI" : "BIOS");
    text(out, "  CPU vendor: ");
    text(out, caps.vendor);
    text(out, "\n");
    text(out, "Online CPUs: ");
    number(out, smp::online_count());
    text(out, "  BSP CET active: ");
    number(out, cpu.cet_active != 0);
    text(out, "\n");
    text(out, "BSP PCID active: ");
    number(out, cpu.pcid_mode);
    text(out, "  INVPCID available: ");
    number(out, caps.invpcid);
    text(out, "\n");
    text(out, "WAITPKG (advertised): ");
    number(out, caps.waitpkg);
    text(out, "  MWAITX (advertised): ");
    number(out, caps.mwaitx);
    text(out, "\n");
    text(out, "Advertisement does not establish CPL3 wait qualification.\n");
    text(out, "Common TSC qualified: ");
    number(out, clock::common_tsc());
    text(out, "  Hz: ");
    number(out, clock::common_tsc_frequency());
    text(out, "\n");
    text(out, "RAM address ceiling (not total bytes): ");
    hex(out, boot.ram_end());
    text(out, "\n");
    text(out, "Framebuffer: ");
    number(out, boot.framebuffer().width);
    text(out, "x");
    number(out, boot.framebuffer().height);
    text(out, "  bpp=");
    number(out, boot.framebuffer().bpp);
    text(out, "\n");
    text(out, "Framebuffer physical: ");
    hex(out, boot.framebuffer().address);
    text(out, "\n");
    text(out, "ACPI root: ");
    text(out, firmware.used_xsdt ? "XSDT" : "RSDT");
    text(out, "  IOAPICs: ");
    number(out, firmware.io_apic_count);
    text(out, "\n");
    text(out, "MCFG ECAM windows: ");
    number(out, firmware.io.ecam_count);
    text(out, "  DMAR present: ");
    number(out, firmware.io.dmar.length != 0);
    text(out, "  IVRS present: ");
    number(out, firmware.io.ivrs.length != 0);
    text(out, "\n");
    text(out, "PCI discovery: ");
    text(out, pci::discovery_state_string(pci.state));
    text(out, "  roots: ");
    number(out, pci.count);
    text(out, "  functions: ");
    number(out, pci.inventory.count);
    text(out, "\n");
    text(out, "DMA remapping active: ");
    number(out, iommu::platform_dma_active());
    text(out, "  IRQ remapping active: ");
    number(out, iommu::platform_interrupts_active());
    text(out, "\nPhysical device handoff remains unqualified.\n");
    text(out, "Detailed ACPI/PCI evidence follows in the transcript pages.\n");
    *out = 0;
}

// Sixteen body rows leave room for the header and explicit snapshot limits in
// the twenty-row ordinary console. Wrap before the hardware's last column so
// a following LF never creates an unintended extra row.
size_t body(const char* snapshot, size_t offset, size_t end, char*& out) {
    unsigned rows = 0, column = 0;
    while (offset < end && rows < 16) {
        char c = snapshot[offset++];
        if (c == '\r')
            continue;
        if (c == '\n') {
            *out++ = '\n';
            column = 0;
            ++rows;
        } else {
            *out++ = c == '\t' ? ' ' : c;
            if (++column == 78) {
                *out++ = '\n';
                column = 0;
                ++rows;
            }
        }
    }
    if (column)
        *out++ = '\n';
    return offset;
}
}

static void run(void*) {
    // Leave the initial userspace completion screen visible before taking a
    // single snapshot. No IRQ-disabled section, renderer lock or log claim is
    // held over either this wait or the page dwell time.
    thread::sleep_until(clock::now() + 10000000000ull);
    hardware_overview();
    BootLog::Window window;
    while (!transcript.window(window))
        thread::sleep_until(clock::now() + 1000000);
    OwnedArray<char> snapshot;
    const auto available = window.end - window.begin;
    const bool allocated = !available || snapshot.allocate(available);
    size_t length = 0;
    while (allocated && length < available) {
        size_t copied = 0;
        const auto result = transcript.read(window.begin + length, snapshot.data + length,
                                            available - length, copied);
        if (result != BootLog::Result::ok || !copied)
            break; // A partial capture is labeled explicitly, never silently retried.
        length += copied;
    }
    unsigned pages = 0;
    for (size_t offset = 0; offset < length; ++pages) {
        auto* out = page;
        offset = body(snapshot.data, offset, length, out);
    }
    if (!pages)
        pages = 1;
    for (uint64_t cycle = 1;; ++cycle) {
        if (fatal_message())
            return;
        auto* heading = page;
        for (unsigned row = 0; row < 20; ++row)
            *heading++ = '\n';
        text(heading, "HARDWARE OVERVIEW cycle ");
        number(heading, cycle);
        text(heading, "\n");
        text(heading, overview);
        *heading = 0;
        display::write(page);
        thread::sleep_until(clock::now() + 5000000000ull);
        size_t offset = 0;
        for (unsigned index = 1; index <= pages; ++index) {
            if (fatal_message())
                return;
            auto* out = page;
            for (unsigned row = 0; row < 20; ++row)
                *out++ = '\n';
            text(out, "BOOT REPLAY page ");
            number(out, index);
            text(out, "/");
            number(out, pages);
            text(out, " cycle ");
            number(out, cycle);
            text(out, "\n");
            text(out, "Snapshot start=");
            number(out, window.begin);
            text(out, " dropped=");
            number(out, window.dropped_spans);
            text(out, " limited=");
            number(out, window.limited_spans);
            text(out, "\n");
            offset = body(snapshot.data, offset, length, out);
            text(out, length == available ? "[fixed snapshot; later events are not replayed]"
                      : allocated         ? "[PARTIAL snapshot; capture changed during copy]"
                                          : "[PARTIAL snapshot; allocation failed]");
            *out = 0;
            display::write(page);
            thread::sleep_until(clock::now() + 3000000000ull);
        }
    }
}

void replay() {
    // The bootstrap continuation is an idle context and cannot sleep. Give
    // presentation its own ordinary schedulable thread.
    auto* worker = thread::create(run, nullptr);
    if (!worker)
        debug::panic("diagnostic", "cannot create replay worker");
    thread::release(*worker);
}
} // namespace kernel::diagnostic
