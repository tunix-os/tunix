#include <kernel/console.hpp>
#include <kernel/memory.hpp>
#include <kernel/interrupts.hpp>
#include <kernel/cpu.hpp>
#include <kernel/acpi.hpp>
#include <kernel/apic.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <kernel/timer.hpp>
#include <kernel/irq.hpp>
#include <kernel/thread.hpp>
#include <kernel/smp.hpp>
#include <kernel/performance.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/userspace.hpp>
#include <stdint.h>

#ifdef TUNIX_INTERRUPT_FAULT_TEST
extern "C" [[noreturn]] void x86_interrupt_fault_test();
#endif

// Boot proceeds with explicit subsystem dependencies: CPU/IRQ state first,
// protected memory next, then firmware/controllers/clocks, threads, and SMP.
extern "C" [[noreturn]] void kernel_main(uint32_t magic, uintptr_t boot_info) {
    kernel::console::initialize();
    kernel::x86::initialize_interrupts();
    if (magic != 0x36d76289 || boot_info == 0) {
        kernel::console::write("tunix: invalid Multiboot2 handoff\n",
                               kernel::console::Color::light_red);
    } else {
        kernel::console::write("Hello world from tunix (x86_64 kernel)!\n");
        if (!kernel::memory::initialize(boot_info)) {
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
            if ((TUNIX_SELF_TESTS && !kernel::x86::foundations_self_test()) ||
                !kernel::acpi::initialize()) {
                kernel::console::write("irq: stage 1 initialization failed\n",
                                       kernel::console::Color::light_red);
            } else {
                KLOG(info, "irq", "ACPI, CPU-local state and deferred-work foundations ready");
                if (!kernel::apic::prepare() || !kernel::apic::initialize_local() ||
                    !kernel::irq::initialize() || (TUNIX_SELF_TESTS && !kernel::apic::self_test()))
                    kernel::debug::panic("apic", "initialization/self-IPI failed");
                KLOG(info, "apic", "backend=%s self-test=%s",
                     kernel::x86::current_cpu().x2apic_mode ? "x2APIC" : "xAPIC",
                     TUNIX_SELF_TESTS ? "passed" : "disabled");

                // Timers need both a continuous reference clock and calibrated local
                // event hardware before thread sleep/preemption tests can run.
                if (!kernel::clock::initialize() || !kernel::clock::initialize_local())
                    kernel::debug::panic("clock", "calibration failed");
                kernel::timer::initialize_local();
                if (TUNIX_SELF_TESTS && !kernel::timer::self_test())
                    kernel::debug::panic("timer", "delivery/cancellation test failed");
                KLOG(info, "timer", "backend=%s self-test=%s",
                     kernel::x86::current_cpu().deadline_timer ? "TSC-deadline" : "LAPIC-countdown",
                     TUNIX_SELF_TESTS ? "passed" : "disabled");
                if (TUNIX_SELF_TESTS && !kernel::irq::external_self_test())
                    kernel::debug::panic("irq", "external delivery failed");
                kernel::thread::initialize_local();
                if (TUNIX_SELF_TESTS && !kernel::thread::self_test())
                    kernel::debug::panic("thread", "yield/sleep test failed");
                KLOG(info, "thread",
                     "process ownership, FIFO, full context and IRQ-return preemption ready");

                // Admit APs before finalizing the common clock epoch. Cross-CPU tests
                // then exercise the same ownership rules used by normal execution.
                if (!kernel::smp::initialize() || (TUNIX_SELF_TESTS && !kernel::smp::self_test()))
                    kernel::debug::panic("smp", "bring-up or cross-CPU test failed");
                kernel::clock::finalize();
                KLOG(info, "smp", "CPUs=%u self-test=%s", uint64_t(kernel::smp::online_count()),
                     TUNIX_SELF_TESTS ? "passed" : "disabled");
                if (TUNIX_SELF_TESTS && !kernel::thread::extended_state_self_test())
                    kernel::debug::panic("xstate", "preemption/state test failed");

                // Publish deferred workers before tests that block on timer callbacks.
                // The final idle loop becomes the normal scheduler entry point.
                if (!kernel::thread::start_workers())
                    kernel::debug::panic("thread", "worker startup failed");
                if (TUNIX_SELF_TESTS && !kernel::x86::hardware_self_test())
                    kernel::debug::panic("hardware", "feature test failed");
                if (TUNIX_SELF_TESTS && !kernel::thread::multitasking_self_test())
                    kernel::debug::panic("thread", "SMP scheduler test failed");
                if (TUNIX_SELF_TESTS && !kernel::thread::extended_state_self_test(true))
                    kernel::debug::panic("xstate", "migration/state test failed");
                if (TUNIX_PERF_TESTS && !kernel::performance_test())
                    kernel::debug::panic("perf", "measurement failed");
                kernel::console::write("tunix: interrupt and kthread bring-up complete\n");
                if ((TUNIX_SELF_TESTS && !kernel::irq::finish_self_tests()) ||
                    !kernel::user::start())
                    kernel::debug::panic("user", "userspace startup failed");
                kernel::thread::idle();
            }
        }
    }
    for (;;) {
        asm volatile("cli; hlt");
    }
}
