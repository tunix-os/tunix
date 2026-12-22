// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::x86 {
constexpr uint16_t kernel_code_selector = 0x08;
constexpr uint16_t kernel_data_selector = 0x10;
constexpr uint16_t user_data_selector = 0x1b;
constexpr uint16_t user_code_selector = 0x23;
constexpr uint16_t tss_selector = 0x28;

// Exact stack layout produced by exception_entry.S; long mode always saves
// SS:RSP, including same-privilege interrupts. Optional SIMD images are separate.
struct InterruptFrame {
    uint64_t cr2;
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t vector, error, rip, cs, rflags, rsp, ss;
};

using InterruptHandler = void (*)(InterruptFrame&);

// Bootstrap CPU only; call with IF clear, before initializing memory.
void initialize_interrupts();
// External/software vectors only (32..255). Null removes a handler. Call with
// IF clear. Hardware handlers clear their source; the APIC core owns EOI.
enum class HandlerState : uint8_t { general_registers, simd };
// General handlers and all their callees must obey the GPR-only contract.
// SIMD handlers receive a clean environment and full interrupted-state saving.
bool set_interrupt_handler(uint8_t vector, InterruptHandler handler,
                           HandlerState state = HandlerState::general_registers);
// Update before entering a userspace task; its kernel stack must be mapped.
bool set_kernel_entry_stack(uintptr_t top);
bool interrupt_stack_guard(uintptr_t address);
bool interrupts_self_test();
}
