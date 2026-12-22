// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/console.hpp>
#include <kernel/memory.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/interrupts.hpp>
#include <kernel/cpu.hpp>
#include <kernel/apic.hpp>
#include <kernel/debug.hpp>
#include <kernel/userspace.hpp>
#include <kernel/process.hpp>
#include <kernel/thread.hpp>
#include <kernel/xstate.hpp>
#include <stddef.h>

extern "C" char stack_bottom[], stack_top[];
extern "C" void (*interrupt_entries[256])();
extern "C" bool x86_interrupt_roundtrip_test();
extern "C" void x86_ist_roundtrip_test();
extern "C" char x86_nmi_probe_return[], x86_mc_probe_return[];
extern "C" char x86_swapgs_probe_return[];
extern "C" const uint32_t x86_handler_state_offset = offsetof(kernel::x86::CpuLocal, handler_state);

namespace kernel::x86 {
void initialize_descriptors(CpuLocal&, uintptr_t);
bool descriptors_self_test();
bool on_interrupt_stack(unsigned index, uintptr_t address, size_t bytes);
}

namespace {
using namespace kernel::x86;

// Hard IRQ/kernel exception accounting includes IST and spurious interrupts.
// Recoverable user faults execute separately in ordinary thread context.
// Assembly invokes the outermost-return scheduling hook after this scope.
class InterruptScope {
public:
    InterruptScope() : cpu_(current_cpu()), preempt_(cpu_.preempt_count) {
        ++cpu_.interrupt_depth;
    }

    ~InterruptScope() {
        if (cpu_.preempt_count != preempt_)
            kernel::debug::panic("irq", "handler leaked preemption exclusion");
        --cpu_.interrupt_depth;
    }

private:
    CpuLocal& cpu_;
    unsigned preempt_;
};

// IDT entries and the IDTR operand are hardware layouts, not ordinary ABI
// structs. Packing and the assertions below protect assembly/hardware offsets.
struct [[gnu::packed]] Gate {
    uint16_t low, selector;
    uint8_t ist, attributes;
    uint16_t middle;
    uint32_t high, reserved;
};

struct [[gnu::packed]] Idtr {
    uint16_t limit;
    uint64_t base;
};

static_assert(sizeof(Gate) == 16 && sizeof(Idtr) == 10);
static_assert(sizeof(InterruptFrame) == 184 && offsetof(InterruptFrame, vector) == 128 &&
              offsetof(InterruptFrame, rip) == 144 && offsetof(InterruptFrame, rsp) == 168);
__attribute__((section(".entry.data"), aligned(4096))) Gate idt[256];
unsigned probe_count, ist_count;
bool probing, probe_ok;

uint64_t flags() {
    uint64_t value;
    asm volatile("pushfq; popq %0" : "=r"(value));
    return value;
}

void hex(uint64_t value) {
    char buffer[19] = "0x0000000000000000";
    for (unsigned i = 0; i < 16; ++i)
        buffer[17 - i] = "0123456789abcdef"[(value >> (i * 4)) & 15];
    kernel::console::write(buffer);
}

// Kernel faults and emergency IST exceptions report without ordinary locks.
// Recoverable user faults are dispatched before entering this fatal path.
[[noreturn]] void fatal(const InterruptFrame& frame) {
    asm volatile("cli");
    kernel::console::write("tunix: exception vector=", kernel::console::Color::light_red);
    hex(frame.vector);
    kernel::console::write(" error=");
    hex(frame.error);
    if (frame.vector == 21) {
        constexpr const char* reasons[] = {"unknown",       "near-return",      "far-return/iret",
                                           "restore-token", "supervisor-token", "indirect-branch"};
        const auto reason = frame.error & 0x7fff;
        kernel::console::write(" control-protection=");
        kernel::console::write(reason < 6 ? reasons[reason] : reasons[0]);
    }
    kernel::console::write(" rip=");
    hex(frame.rip);
    kernel::console::write(" cr2=");
    hex(frame.cr2);
    if (auto address = kernel::memory::kernel_link_address(frame.rip)) {
        kernel::console::write(" link-rip=");
        hex(address);
    }
    if (frame.vector == 8 &&
        on_interrupt_stack(0, reinterpret_cast<uintptr_t>(&frame), sizeof(frame)))
        kernel::console::write(" stack=IST1");
    kernel::console::write("\n");
    kernel::diagnostic::fatal_exception(frame.vector, frame.error, frame.rip, frame.cr2);
    for (;;)
        asm volatile("cli; hlt");
}

void probe(InterruptFrame& frame) {
    ++probe_count;
    probe_ok = frame.vector == 0xf0 && frame.error == 0 && frame.cs == kernel_code_selector &&
               frame.rax == 1 && frame.r15 == 15 && (frame.rflags & 0x401) == 0x401 &&
               !(flags() & 0x600); // Assembly cleared DF; interrupt gate cleared IF.
    // Exercise restoration even if C++ happens to leave these registers alone.
    asm volatile("xor %%eax, %%eax; xor %%ecx, %%ecx; xor %%edx, %%edx;"
                 "xor %%esi, %%esi; xor %%edi, %%edi; xor %%r8d, %%r8d;"
                 "xor %%r9d, %%r9d; xor %%r10d, %%r10d; xor %%r11d, %%r11d"
                 :
                 :
                 : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "cc");
}
}

namespace kernel::x86 {

// Install descriptors and GS before constructing the shared IDT. Every
// gate stays kernel-only except INT3, which userspace debuggers may execute.
void initialize_interrupts() {
    asm volatile("cli" : : : "memory");
    // BIOS legacy PIC compatibility only. No IRQ is routed or enabled yet.
    asm volatile("outb %0, $0x21; outb %0, $0xa1" : : "a"(uint8_t(0xff)) : "memory");
    auto& cpu = bootstrap_cpu();
    cpu.boot_stack_bottom = uintptr_t(stack_bottom);
    cpu.boot_stack_top = uintptr_t(stack_top);
    initialize_descriptors(cpu, cpu.boot_stack_top);
    initialize_cpu_local(cpu);
    for (unsigned i = 0; i < 256; ++i) {
        const auto address = reinterpret_cast<uintptr_t>(interrupt_entries[i]);
        const uint8_t ist = i == 8 ? 1 : i == 2 ? 2 : i == 18 ? 3 : 0;
        idt[i] = {uint16_t(address),       kernel_code_selector,    ist, 0x8e,
                  uint16_t(address >> 16), uint32_t(address >> 32), 0};
        if (i == 3)
            idt[i].attributes = 0xee; // INT3 is the userspace breakpoint exception.
    }
    const Idtr descriptor{sizeof(idt) - 1, reinterpret_cast<uintptr_t>(idt)};
    asm volatile("lidt %0" : : "m"(descriptor) : "memory");
}

void initialize_secondary_interrupts(CpuLocal& cpu, uintptr_t bottom, uintptr_t top) {
    cpu.boot_stack_bottom = bottom;
    cpu.boot_stack_top = top;
    initialize_descriptors(cpu, top);
    initialize_cpu_local(cpu);
    const Idtr descriptor{sizeof(idt) - 1, reinterpret_cast<uintptr_t>(idt)};
    asm volatile("lidt %0" : : "m"(descriptor) : "memory");
}

// SIMD handlers run on the interrupted kernel stack. Verify the private
// spill fits, including alignment and room to enter the handler, before
// extending RSP. Architectural exception vectors cannot opt in.
extern "C" void x86_xstate_irq_check(const InterruptFrame* frame) {
    const auto address = uintptr_t(frame);
    const auto& cpu = current_cpu();
    const auto bottom = address >= cpu.boot_stack_bottom && address < cpu.boot_stack_top
                            ? cpu.boot_stack_bottom
                            : thread::stack_base_for(address);
    constexpr size_t dispatch_room = 4096;
    if (!bottom || address - bottom < xstate::bytes() + 63 + dispatch_room)
        debug::panic("xstate", "insufficient interrupt stack for SIMD spill");
}

bool set_interrupt_handler(uint8_t vector, InterruptHandler handler, HandlerState state) {
    if (vector < 32 || (flags() & (1u << 9)))
        return false;
    current_cpu().handlers[vector] = handler;
    current_cpu().handler_state[vector] = handler ? state : HandlerState::general_registers;
    return true;
}

bool interrupts_self_test() {
    Idtr descriptor{};
    asm volatile("sidt %0" : "=m"(descriptor));
    if (!descriptors_self_test() || descriptor.base != reinterpret_cast<uintptr_t>(idt) ||
        descriptor.limit != sizeof(idt) - 1 || (flags() & (1u << 9)))
        return false;
    if (set_interrupt_handler(14, probe) || set_kernel_entry_stack(0) ||
        set_kernel_entry_stack(1) || set_kernel_entry_stack(0x0000800000000000ull))
        return false;
    for (unsigned i = 0; i < 256; ++i) {
        const auto& gate = idt[i];
        const auto address =
            uint64_t(gate.low) | uint64_t(gate.middle) << 16 | uint64_t(gate.high) << 32;
        if (address != reinterpret_cast<uintptr_t>(interrupt_entries[i]) ||
            gate.attributes != (i == 3 ? 0xee : 0x8e) || gate.selector != kernel_code_selector ||
            gate.reserved ||
            gate.ist != (i == 8    ? 1
                         : i == 2  ? 2
                         : i == 18 ? 3
                                   : 0))
            return false;
    }
    probe_count = ist_count = 0;
    probe_ok = false;
    if (!set_interrupt_handler(0xf0, probe))
        return false;
    const bool restored = x86_interrupt_roundtrip_test();
    set_interrupt_handler(0xf0, nullptr);
    probing = true;
    x86_ist_roundtrip_test();
    probing = false;
    return restored && probe_ok && probe_count == 1 && ist_count == 3;
}
}

// Account nesting before dispatch and finish device EOI before the assembly
// return hook considers preemption. Unexpected vectors remain fatal.
extern "C" void x86_interrupt_dispatch(kernel::x86::InterruptFrame& frame) {
    using namespace kernel::x86;
    // Assembly established trusted CPU GS. IST exceptions may interrupt a
    // publication with IF clear; leave their time in the interrupted category.
    const bool emergency = frame.vector == 2 || frame.vector == 8 || frame.vector == 18;
    if (!emergency && frame.cs == user_code_selector)
        kernel::process::execution_mode(kernel::account::Mode::kernel);

    struct IrqTime {
        bool active;
        kernel::account::Mode previous;

        explicit IrqTime(bool enabled)
            : active(enabled), previous(kernel::account::Mode::inactive) {
            if (active)
                previous = kernel::process::execution_mode(kernel::account::Mode::irq);
        }

        ~IrqTime() {
            if (active && previous != kernel::account::Mode::inactive)
                kernel::process::execution_mode(previous);
        }
    } irq_time(!emergency && frame.vector >= 32 && frame.vector < 256);

    if (frame.vector == 256 && frame.cs == user_code_selector) {
        kernel::user::syscall(frame);
        return;
    }
    if (frame.vector < 32 && frame.vector != 2 && frame.vector != 8 && frame.vector != 18 &&
        frame.cs == user_code_selector && kernel::user::fault(frame))
        return;
    if ((frame.cs != kernel_code_selector && frame.cs != user_code_selector) || frame.vector >= 256)
        fatal(frame);
    InterruptScope scope;
    if (probing &&
        ((frame.vector == 2 &&
          (frame.rip == reinterpret_cast<uintptr_t>(x86_nmi_probe_return) ||
           frame.rip == reinterpret_cast<uintptr_t>(x86_swapgs_probe_return))) ||
         (frame.vector == 18 && frame.rip == reinterpret_cast<uintptr_t>(x86_mc_probe_return)))) {
        if (!on_interrupt_stack(frame.vector == 2 ? 1 : 2, reinterpret_cast<uintptr_t>(&frame),
                                sizeof(frame)))
            fatal(frame);
        ++ist_count;
        return;
    }
    auto& cpu = current_cpu();
    if (cpu.handler_state[frame.vector] == HandlerState::simd)
        ++cpu.simd_interrupts;
    else
        ++cpu.general_interrupts;
    if (kernel::apic::dispatch(frame))
        return;
    if (frame.vector >= 32 && cpu.handlers[frame.vector]) {
        cpu.handlers[frame.vector](frame);
        return;
    }
    fatal(frame);
}
