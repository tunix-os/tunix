// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/apic.hpp>
#include <kernel/irq.hpp>
#include <kernel/acpi.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/debug.hpp>

namespace kernel::apic {
namespace {
volatile uint32_t* registers;
uint64_t local_apic_base;
bool use_x2apic;

void pic_write(uint16_t port, uint8_t value) {
    x86::out8(port, value);
    x86::out8(0x80, 0);
}

void error(x86::InterruptFrame&) {
    write(0x280, 0);
    x86::current_cpu().apic_errors += read(0x280) != 0;
}

void test(x86::InterruptFrame&) {}
}

uint32_t read(unsigned offset) {
    return x86::current_cpu().x2apic_mode ? uint32_t(x86::rdmsr(0x800 + offset / 16))
                                          : registers[offset / 4];
}

void write(unsigned offset, uint32_t value) {
    if (x86::current_cpu().x2apic_mode)
        x86::wrmsr(0x800 + offset / 16, value);
    else {
        registers[offset / 4] = value;
        asm volatile("" : : : "memory");
    }
}

void report_mapping_failure(const char* controller, uint64_t address) {
    memory::FirmwareMemory firmware{};
    const auto& boot = memory::boot_information();
    const memory::Range page{address, address + memory::page_size};
    const bool described = boot.firmware_memory(page, firmware);
    KLOG(error, "apic",
         "%s MMIO mapping refused address=%x RAM-alias=%u firmware-policy=%u firmware-WB=%u",
         controller, address, uint64_t(memory::physical_pointer({address}) != nullptr),
         uint64_t(described), uint64_t(described && firmware.write_back));
}

// Validate the firmware/controller address before using its MMIO mapping.
// Legacy PIC lines remain masked while APIC routing is established.
bool prepare() {
    if (!x86::current_cpu().capabilities.apic) {
        KLOG(error, "apic", "CPUID does not advertise a local APIC");
        return false;
    }
    const auto base_msr = x86::rdmsr(0x1b);
    const auto base = base_msr & 0x000ffffffffff000ull;
    const auto firmware = acpi::platform().local_apic_address;
    if (base != firmware) {
        KLOG(error, "apic", "local APIC base mismatch IA32_APIC_BASE=%x MADT=%x", base_msr,
             firmware);
        return false;
    }
    local_apic_base = base;
    // Select once, before starting APs. All ICR writers use the same
    // destination model. Firmware-active x2APIC stays in MSR mode.
    const bool firmware_x2 = base_msr & (1ull << 10);
    const auto& dmar = acpi::platform().io.dmar;
    const bool opt_out = dmar.length >= 48 && (dmar.bytes[37] & 2);
    use_x2apic = firmware_x2 || (x86::current_cpu().capabilities.x2apic && !opt_out);
#ifdef TUNIX_FORCE_XAPIC
    if (firmware_x2)
        return false;
    use_x2apic = false;
#endif
    if (!use_x2apic) {
        const auto mapping = memory::map_device({base}, 1);
        if (!mapping.base) {
            report_mapping_failure("local APIC", base);
            return false;
        }
        registers = static_cast<volatile uint32_t*>(mapping.base);
    }
    if (!acpi::platform().legacy_pic)
        return true;
    // Remap both 8259s into reserved vectors, then mask every legacy line.
    pic_write(0x20, 0x11);
    pic_write(0xa0, 0x11);
    pic_write(0x21, 0x20);
    pic_write(0xa1, 0x28);
    pic_write(0x21, 4);
    pic_write(0xa1, 2);
    pic_write(0x21, 1);
    pic_write(0xa1, 1);
    pic_write(0x21, 0xff);
    pic_write(0xa1, 0xff);
    return true;
}

// Each CPU initializes the selected controller backend and masks unused local
// sources before enabling delivery. Firmware-active x2APIC is never downgraded.
bool initialize_local() {
    auto& cpu = x86::current_cpu();
    auto base = x86::rdmsr(0x1b);
    if (!cpu.capabilities.apic || (base & 0x000ffffffffff000ull) != local_apic_base) {
        KLOG(error, "apic", "local APIC rejected CPUID.apic=%u IA32_APIC_BASE=%x mapped=%x",
             uint64_t(cpu.capabilities.apic), base, local_apic_base);
        return false;
    }
    const bool use_x2 = use_x2apic;
    if ((use_x2 && !cpu.capabilities.x2apic) || (!use_x2 && (base & (1ull << 10)))) {
        KLOG(error, "apic", "CPU cannot enter the selected local APIC mode");
        return false;
    }
    if (!(base & (1ull << 11))) {
        base |= 1ull << 11;
        x86::wrmsr(0x1b, base);
    }
    if (use_x2)
        x86::wrmsr(0x1b, base | (1ull << 10));
    cpu.x2apic_mode = use_x2;
    cpu.apic_id = {use_x2 ? read(0x20) : read(0x20) >> 24};
    const auto version = read(0x30);
    const auto maximum_lvt = (version >> 16) & 255;
    if (maximum_lvt < 3) {
        KLOG(error, "apic", "local APIC has too few LVT entries id=%u version-register=%x",
             uint64_t(cpu.apic_id.value), uint64_t(version));
        return false;
    }
    write(0x320, 1u << 16);
    write(0x350, 1u << 16);
    write(0x360, 1u << 16);
    if (maximum_lvt >= 4)
        write(0x340, 1u << 16);
    if (maximum_lvt >= 5)
        write(0x330, 1u << 16);
    if (maximum_lvt >= 6)
        write(0x2f0, 1u << 16);
    cpu.handlers[error_vector] = error;
    write(0x370, error_vector);
    write(0x280, 0);
    (void)read(0x280);
    // Like Linux setup_local_APIC, reserve exception priority classes and
    // acknowledge stale in-service vectors before enabling local delivery.
    write(0x80, 0x10);
    for (unsigned round = 0; round < 512; ++round) {
        unsigned in_service = 0;
        uint32_t pending = 0;
        for (unsigned i = 0; i < 8; ++i) {
            uint32_t bits = read(0x100 + i * 16);
            while (bits) {
                bits &= bits - 1;
                ++in_service;
            }
            pending |= read(0x200 + i * 16);
        }
        if (!in_service && !pending)
            break;
        for (unsigned i = 0; i < in_service; ++i)
            write(0xb0, 0);
        if (round == 511)
            KLOG(warning, "apic", "pending interrupts remain during CPU initialization");
    }
    write(0xf0, 0x100 | spurious_vector); // Keep EOI broadcasts enabled.
    const auto& platform = acpi::platform();
    uint32_t uid = UINT32_MAX;
    for (size_t i = 0; i < platform.processor_count; ++i)
        if (platform.processors[i].apic_id == cpu.apic_id.value)
            uid = platform.processors[i].uid;
    if (uid == UINT32_MAX) {
        KLOG(error, "apic", "local APIC id=%u has no usable MADT UID", uint64_t(cpu.apic_id.value));
        return false;
    }
    bool configured[2]{};
    for (size_t i = 0; i < platform.nmi_count; ++i) {
        const auto& nmi = platform.nmis[i];
        if (!nmi.local || (!nmi.all_processors && nmi.uid != uid))
            continue;
        if (configured[nmi.lint]) {
            KLOG(error, "apic", "duplicate local NMI route uid=%u lint=%u", uint64_t(uid),
                 uint64_t(nmi.lint));
            return false;
        }
        configured[nmi.lint] = true;
        const uint32_t bits = 0x400 | ((nmi.flags & 3) == 3 ? 1u << 13 : 0) |
                              (((nmi.flags >> 2) & 3) == 3 ? 1u << 15 : 0);
        write(nmi.lint ? 0x360 : 0x350, bits);
    }
    cpu.apic_ready = true;
    return true;
}

// Publish memory-backed work before the IPI can arrive. xAPIC uses a split
// ICR write; x2APIC can write the full destination and command in one MSR.
bool send(x86::ApicId destination, uint32_t command) {
    x86::IrqGuard guard;
    if (!x86::current_cpu().apic_ready)
        return false;
    // Order published work before delivery, including x2APIC's special WRMSR.
    asm volatile("mfence; lfence" : : : "memory");
    if (x86::current_cpu().x2apic_mode) {
        if (destination.value == x86::current_cpu().apic_id.value && command < 256) {
            x86::wrmsr(0x83f, command);
            return true; // x2APIC's dedicated self-IPI register.
        }
        x86::wrmsr(0x830, (uint64_t(destination.value) << 32) | command);
        return true;
    }
    if (destination.value > 255)
        return false;
    for (unsigned tries = 0; tries < 1000000; ++tries) {
        if (!(read(0x300) & (1u << 12))) {
            write(0x310, destination.value << 24);
            write(0x300, command);
            return true;
        }
        x86::pause();
    }
    return false;
}

bool pending(uint8_t vector) {
    const auto mask = 1u << (vector & 31);
    return (read(0x100 + (vector / 32) * 16) | read(0x200 + (vector / 32) * 16)) & mask;
}

// An in-service LAPIC bit distinguishes hardware delivery from software INT.
// The core owns EOI after the device handler has deasserted any level source.
bool dispatch(x86::InterruptFrame& frame) {
    auto& cpu = x86::current_cpu();
    if (!cpu.apic_ready || frame.vector < 32)
        return false;
    if (frame.vector == spurious_vector) {
        ++cpu.spurious_interrupts;
        return true;
    }
    const auto vector = unsigned(frame.vector);
    if (!(read(0x100 + (vector / 32) * 16) & (1u << (vector & 31))))
        return false;
    ++cpu.hardware_interrupts;
    if (cpu.handlers[vector])
        cpu.handlers[vector](frame);
    else
        ++cpu.stray_interrupts;
    if (cpu.x2apic_mode)
        asm volatile("mfence; lfence" : : : "memory");
    write(0xb0, 0);
    irq::finish_eoi(vector);
    return true;
}

bool self_test() {
    auto& cpu = x86::current_cpu();
    cpu.handlers[test_vector] = test;
    const auto before = cpu.hardware_interrupts;
    if (!send(cpu.apic_id, test_vector))
        return false;
    x86::enable_interrupts();
    for (unsigned i = 0;
         i < 10000000 && __atomic_load_n(&cpu.hardware_interrupts, __ATOMIC_RELAXED) == before; ++i)
        x86::pause();
    x86::disable_interrupts();
    cpu.handlers[test_vector] = nullptr;
    if (cpu.hardware_interrupts != before + 1 || pending(test_vector))
        return false;
    const auto count = cpu.spurious_interrupts;
    asm volatile("int $0xff"
                 :
                 :
                 : "memory"); // Dispatch policy only; self-IPI above proves hardware.
    return cpu.spurious_interrupts == count + 1;
}
}
