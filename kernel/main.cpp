// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/random.hpp>
#include <kernel/sha256.hpp>
#include <kernel/log.hpp>
#include <kernel/console.hpp>
#include <kernel/memory.hpp>
#include <kernel/interrupts.hpp>
#include <kernel/cpu.hpp>
#include <kernel/acpi.hpp>
#include <kernel/acpi_namespace.hpp>
#include <kernel/pci.hpp>
#include <kernel/device_tree.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/iommu_platform.hpp>
#include <kernel/apic.hpp>
#include <kernel/debug.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/clock.hpp>
#include <kernel/timer.hpp>
#include <kernel/irq.hpp>
#include <kernel/thread.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/smp.hpp>
#include <kernel/performance.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/userspace.hpp>
#include <kernel/virtual_memory.hpp>
#include <stdint.h>

#ifdef TUNIX_INTERRUPT_FAULT_TEST
extern "C" [[noreturn]] void x86_interrupt_fault_test();
#endif

#ifdef TUNIX_CET_FAULT_TEST
extern "C" [[noreturn]] void x86_cet_fault_test(uintptr_t address);
#endif

extern "C" [[noreturn]] void x86_cet_start(void (*continuation)(void*), void* argument);

[[noreturn]] static void kernel_run(void*) {
    kernel::diagnostic::checkpoint("13 kernel CET continuation");
    uintptr_t ssp = 0;
    asm volatile("rdsspq %0" : "+r"(ssp));
    if (!ssp || !kernel::x86::current_cpu().cet_active)
        kernel::debug::panic("cet", "supervisor shadow stack inactive");
#ifdef TUNIX_CET_FAULT_TEST
    uintptr_t target = kernel::x86::current_cpu().kernel_shadow_top + 8 - 8 * 4096;
#if TUNIX_CET_FAULT_TEST == 3
    kernel::memory::Mapping mapping;
    if (!kernel::memory::query({ssp}, mapping))
        kernel::debug::panic("cet", "shadow alias lookup failed");
    target = kernel::memory::direct_base + mapping.physical.value;
#endif
    x86_cet_fault_test(target);
#endif
    if (TUNIX_SELF_TESTS && !kernel::x86::interrupts_self_test())
        kernel::debug::panic("cet", "protected IRQ/IST return failed");
    KLOG(info, "cet", "supervisor shadow stack and protected IRQ/IST return ready");
    if (TUNIX_SELF_TESTS && !kernel::thread::self_test())
        kernel::debug::panic("thread", "yield/sleep test failed");
    KLOG(info, "thread", "process ownership, full context and IRQ-return preemption ready");

    // Admit APs before finalizing the common clock epoch. Cross-CPU tests
    // then exercise the same ownership rules used by normal execution.
    kernel::diagnostic::checkpoint("14 SMP startup");
    if (!kernel::smp::initialize() || (TUNIX_SELF_TESTS && !kernel::smp::self_test()))
        kernel::debug::panic("smp", "bring-up or cross-CPU test failed");
    kernel::diagnostic::checkpoint("15 common clock and topology");
    kernel::clock::finalize();
    kernel::x86::topology::initialize();
    kernel::thread::initialize_domains();
    kernel::crypto::enable_sha256();
    KLOG(info, "smp", "CPUs=%u self-test=%s", uint64_t(kernel::smp::online_count()),
         TUNIX_SELF_TESTS ? "passed" : "disabled");
    if (TUNIX_SELF_TESTS && !kernel::thread::extended_state_self_test())
        kernel::debug::panic("xstate", "preemption/state test failed");

    // Publish deferred workers before tests that block on timer callbacks.
    // The final idle loop becomes the normal scheduler entry point.
    kernel::diagnostic::checkpoint("16 deferred workers");
    if (!kernel::thread::start_workers())
        kernel::debug::panic("thread", "worker startup failed");
    if (!kernel::random::initialize())
        kernel::debug::panic("random", "entropy collector startup failed");
    if (!kernel::logging::initialize())
        kernel::debug::panic("log", "notification worker startup failed");
    if (TUNIX_SELF_TESTS && !kernel::x86::hardware_self_test())
        kernel::debug::panic("hardware", "feature test failed");
    if (TUNIX_SELF_TESTS && !kernel::thread::multitasking_self_test())
        kernel::debug::panic("thread", "SMP scheduler test failed");
    if (TUNIX_SELF_TESTS && !kernel::thread::extended_state_self_test(true))
        kernel::debug::panic("xstate", "migration/state test failed");
    if (TUNIX_PERF_TESTS && !kernel::performance_test())
        kernel::debug::panic("perf", "measurement failed");
    if (TUNIX_SCHED_BENCHMARK && !kernel::scheduler_benchmark())
        kernel::debug::panic("sched-bench", "measurement failed");
    kernel::diagnostic::checkpoint("17 ACPI namespace and hardware runtime");
#if TUNIX_HARDWARE_SURVEY
    kernel::iommu::survey_amd_units();
#endif
    if (TUNIX_ACPI_NAMESPACE && !kernel::acpi::discover_namespace()) {
        if (TUNIX_PCI_DISCOVERY != 3) {
            kernel::debug::panic("acpi", "namespace discovery failed");
        }
        KLOG(warning, "acpi", "namespace discovery unavailable; PCI roots not published");
    }
    kernel::diagnostic::checkpoint("18 PCI discovery and resources");
    if (TUNIX_PCI_DISCOVERY && !kernel::pci::discover_platform()) {
        if (TUNIX_PCI_DISCOVERY != 3) {
            kernel::debug::panic("pci", "required inventory incomplete");
        }
    }
    if (TUNIX_PCI_RESOURCES &&
        !kernel::pci::run_resource_laboratory(kernel::pci::platform_inventory())) {
        kernel::debug::panic("pci", "laboratory fixture failed");
    }
    if (!kernel::devtree::initialize())
        kernel::debug::panic("devices", "cannot publish PCI inventory");
    kernel::diagnostic::checkpoint("19 IOMMU admission");
    if (TUNIX_IOMMU_BOOT && !TUNIX_IOMMU_LAB && !kernel::iommu::initialize_platform()) {
        kernel::debug::panic("iommu", "platform initialization failed; hardware/backing retained");
    }
    kernel::diagnostic::checkpoint("20 platform summary");
    kernel::pci::print_platform_summary();
#if TUNIX_HARDWARE_SURVEY
    kernel::iommu::survey_platform();
#endif
    kernel::console::write("tunix: interrupt and kthread bring-up complete\n");
    kernel::diagnostic::checkpoint("21 userspace startup");
    if (TUNIX_USER_ASLR) {
        if (!kernel::random::wait_initial_seed())
            kernel::debug::panic("random", "no trusted seed for userspace ASLR");
    } else {
        KLOG(warning, "user", "ASLR disabled by build configuration");
    }
#if TUNIX_HARDWARE_SURVEY
    kernel::diagnostic::seal();
#endif
    if ((TUNIX_SELF_TESTS && !kernel::irq::finish_self_tests()) || !kernel::user::start())
        kernel::debug::panic("user", "userspace startup failed");
    kernel::diagnostic::replay();
    kernel::thread::idle();
}

// Boot proceeds with explicit subsystem dependencies: CPU/IRQ state first,
// protected memory next, then firmware/controllers/clocks, threads, and SMP.
extern "C" [[noreturn]] void kernel_main(uint32_t magic, uintptr_t boot_info) {
    kernel::console::initialize();
    kernel::diagnostic::begin();
    kernel::diagnostic::checkpoint("01 CPU-local state and descriptors");
    kernel::x86::initialize_interrupts();
    if (magic != 0x36d76289 || boot_info == 0) {
        if constexpr (TUNIX_DIAGNOSTIC_BOOT)
            kernel::debug::panic("boot", "invalid Multiboot2 handoff");
        kernel::console::write("tunix: invalid Multiboot2 handoff\n",
                               kernel::console::Color::light_red);
    } else {
        if (!kernel::memory::initialize(boot_info)) {
            if constexpr (TUNIX_DIAGNOSTIC_BOOT)
                kernel::debug::panic("boot", "memory/display initialization failed");
            kernel::console::write("tunix: memory initialization failed\n",
                                   kernel::console::Color::light_red);
        } else if (TUNIX_SELF_TESTS && !kernel::x86::interrupts_self_test()) {
            kernel::console::write("tunix: interrupt self-test failed\n",
                                   kernel::console::Color::light_red);
        } else {
#ifdef TUNIX_INTERRUPT_FAULT_TEST
            x86_interrupt_fault_test();
#endif
            if (TUNIX_SELF_TESTS)
                KLOG(info, "irq", "GDT/TSS, IDT, register return and IST self-test passed");
            kernel::diagnostic::checkpoint("08 ACPI tables");
            if ((TUNIX_SELF_TESTS && !kernel::x86::foundations_self_test()) ||
                !kernel::acpi::initialize()) {
                if constexpr (TUNIX_DIAGNOSTIC_BOOT)
                    kernel::debug::panic("acpi", "table/CPU discovery failed");
                kernel::console::write("irq: stage 1 initialization failed\n",
                                       kernel::console::Color::light_red);
            } else {
                kernel::diagnostic::prepare_transcript(kernel::acpi::platform().processor_count);
                KLOG(info, "irq", "ACPI, CPU-local state and deferred-work foundations ready");
                kernel::diagnostic::checkpoint("09 APIC and IRQ routing");
                if (!kernel::apic::prepare())
                    kernel::debug::panic("apic", "local APIC preparation failed");
                if (!kernel::apic::initialize_local())
                    kernel::debug::panic("apic", "BSP local APIC initialization failed");
                if (!kernel::irq::initialize())
                    kernel::debug::panic("irq", "I/O APIC initialization failed");
                if (TUNIX_SELF_TESTS && !kernel::apic::self_test())
                    kernel::debug::panic("apic", "self-IPI failed");
                KLOG(info, "apic", "backend=%s self-test=%s",
                     kernel::x86::current_cpu().x2apic_mode ? "x2APIC" : "xAPIC",
                     TUNIX_SELF_TESTS ? "passed" : "disabled");

                // Timers need both a continuous reference clock and calibrated local
                // event hardware before thread sleep/preemption tests can run.
                kernel::diagnostic::checkpoint("10 reference clock calibration");
                if (!kernel::clock::initialize() || !kernel::clock::initialize_local())
                    kernel::debug::panic("clock", "calibration failed");
                kernel::diagnostic::checkpoint("11 timer queues");
                kernel::timer::initialize_local();
                if (TUNIX_SELF_TESTS && !kernel::timer::self_test())
                    kernel::debug::panic("timer", "delivery/cancellation test failed");
                KLOG(info, "timer", "backend=%s self-test=%s",
                     kernel::x86::current_cpu().deadline_timer ? "TSC-deadline" : "LAPIC-countdown",
                     TUNIX_SELF_TESTS ? "passed" : "disabled");
                if (TUNIX_SELF_TESTS && !kernel::irq::external_self_test())
                    kernel::debug::panic("irq", "external delivery failed");
                kernel::diagnostic::checkpoint("12 BSP scheduler");
                kernel::task_resource::initialize(kernel::memory::pages.managed_pages() *
                                                      kernel::memory::page_size,
                                                  kernel::thread::admission_cost());
                kernel::thread::initialize_local();
                x86_cet_start(kernel_run, nullptr);
            }
        }
    }
    for (;;) {
        asm volatile("cli; hlt");
    }
}
