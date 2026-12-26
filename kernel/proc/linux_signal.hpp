// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "user_internal.hpp"

// Linux x86-64 rt_sigframe layout. See arch/x86/include/asm/sigframe.h,
// uapi/asm/sigcontext.h and asm-generic/ucontext.h. Libc's ucontext_t
// reserves additional mask space. Only the kernel's 64 bits precede info.
namespace kernel::user::linux_signal {
inline constexpr uint64_t restorer = 0x04000000;

struct Registers {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t di, si, bp, bx, dx, ax, cx, sp, ip, flags;
    uint16_t cs, gs, fs, ss;
    uint64_t error, trap, old_mask, cr2, fpstate, reserved[8];
};

struct Context {
    uint64_t flags, link;
    tunix_sigstack stack;
    Registers registers;
    uint64_t mask;
};

struct Info {
    int32_t signo, error, code, padding;

    union {
        struct {
            int32_t pid;
            uint32_t uid;
            int32_t status;
        } sender;

        struct {
            int32_t pid;
            uint32_t uid;
            uint64_t value;
        } queued;

        uint64_t fault;
        uint64_t payload[14];
    };
};

struct Frame {
    uint64_t restorer;
    Context context;
    Info info;
};

static_assert(sizeof(Registers) == 256 && sizeof(Info) == 128 && sizeof(Frame) == 440);
static_assert(offsetof(Frame, info) == 312 && offsetof(Context, registers) == 40);
static_assert(sizeof(tunix_sigaction) == 32 && offsetof(tunix_sigaction, restorer) == 16 &&
              sizeof(tunix_sigstack) == 24 && offsetof(tunix_sigstack, size) == 16);

/** Shared by rt_sigaction, rt_sigtimedwait and waitid. Only the sender
 * and signal fields corresponding to this event cross the ABI boundary. */
inline void describe(Info& result, const tunix_siginfo_v2& info) {
    result.signo = info.base.signo;
    result.code = info.base.code;
    if (info.base.code > 0 && info.base.code != TU_SI_KERNEL && info.base.signo != TU_SIGCHLD)
        result.fault = info.base.address;
    else if (info.base.code == -1) // SI_QUEUE
        result.queued = {info.base.pid, info.uid, info.base.address};
    else
        result.sender = {info.base.pid, info.uid, info.base.status};
}

inline bool copy_info(Space& space, uintptr_t address, const tunix_siginfo_v2& info) {
    Info out{};
    describe(out, info);
    return copy_to(space, address, &out, sizeof(out));
}

/** Publish the public frame only. SIMD/PKRU remain in the task's charged
 * kernel save, so fpstate is null. Do not copy unrelated CR2 contents. */
inline bool publish(Task& task, const tunix_siginfo_v2& info, uint64_t restorer_address,
                    bool on_alternate) {
    const auto& save = *task.signal_frame;
    const auto& f = save.frame;
    Frame out;
    __builtin_memset(&out, 0, sizeof(out)); // Includes inactive siginfo union bytes.
    out.restorer = restorer_address;
    auto& context = out.context;
    context.flags = 2; // UC_SIGCONTEXT_SS
    context.stack = {task.alternate_stack,
                     !task.alternate_stack_size ? TU_SS_DISABLE
                     : on_alternate             ? TU_SS_ONSTACK
                                                : 0,
                     0, task.alternate_stack_size};
    context.mask = save.mask;
    const bool fault =
        info.base.code > 0 && info.base.code != TU_SI_KERNEL && info.base.signo != TU_SIGCHLD;
    context.registers = {f.r8,
                         f.r9,
                         f.r10,
                         f.r11,
                         f.r12,
                         f.r13,
                         f.r14,
                         f.r15,
                         f.rdi,
                         f.rsi,
                         f.rbp,
                         f.rbx,
                         f.rdx,
                         f.rax,
                         f.rcx,
                         f.rsp,
                         f.rip,
                         f.rflags,
                         uint16_t(f.cs),
                         0,
                         0,
                         uint16_t(f.ss),
                         fault ? f.error : 0,
                         fault ? f.vector : 0,
                         save.mask,
                         fault && f.vector == 14 ? f.cr2 : 0,
                         0,
                         {}};
    describe(out.info, info);
    return copy_to(*task.process->space, save.address, &out, sizeof(out));
}

/** Import only general registers, flags and mask. The common sigreturn
 * path authenticates the shadow return, validates RIP/RSP, sanitizes flags
 * and restores the kernel-held extended state. */
inline bool restore(Task& task, x86::InterruptFrame& frame, uint64_t& mask) {
    Context context;
    const auto address = task.signal_frame->address + offsetof(Frame, context);
    if (!copy_from(*task.process->space, &context, address, sizeof(context)))
        return false;
    const auto& r = context.registers;
    frame.r8 = r.r8;
    frame.r9 = r.r9;
    frame.r10 = r.r10;
    frame.r11 = r.r11;
    frame.r12 = r.r12;
    frame.r13 = r.r13;
    frame.r14 = r.r14;
    frame.r15 = r.r15;
    frame.rdi = r.di;
    frame.rsi = r.si;
    frame.rbp = r.bp;
    frame.rbx = r.bx;
    frame.rdx = r.dx;
    frame.rax = r.ax;
    frame.rcx = r.cx;
    frame.rsp = r.sp;
    frame.rip = r.ip;
    frame.rflags = r.flags;
    mask = context.mask;
    return true;
}
}
