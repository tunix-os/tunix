/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .entry.text,"ax"
.code64
.extern x86_interrupt_dispatch
.altmacro
.macro handler number
.global interrupt_\number
interrupt_\number:
    /* Normalize to [vector, error, RIP, CS, RFLAGS, RSP, SS]. Only hardware
       exceptions push error codes; never use INT on these exception vectors. */
    .if (\number != 8) && (\number != 10) && (\number != 11) && (\number != 12) && (\number != 13) && (\number != 14) && (\number != 17) && (\number != 21) && (\number != 29) && (\number != 30)
        pushq $0
    .endif
    pushq $\number
    jmp interrupt_common
.endm
.set vector, 0
.rept 256
    handler %vector
    .set vector, vector + 1
.endr

.global x86_syscall_entry
.type x86_syscall_entry,@function
x86_syscall_entry:
    /* SYSCALL does not change RSP. IF is masked by FMASK, and an NMI uses
     * its IST stack if it arrives anywhere in this transition. */
    swapgs
    mov %rsp, %gs:16
    mov %gs:8, %rsp
    pushq $0x1b
    pushq %gs:16
    push %r11
    pushq $0x23
    push %rcx
    pushq $0
    pushq $256
    jmp interrupt_common
.size x86_syscall_entry, .-x86_syscall_entry

/* This push order is the InterruptFrame ABI. Save all GPRs even though
 * C++ follows SysV: interrupted code did not make an ordinary function call. */
interrupt_common:
    push %rax
    push %rcx
    push %rdx
    push %rbx
    push %rbp
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    /* Snapshot fault address before another exception can overwrite CR2.
     * The frame anchor survives temporary alignment and optional SIMD storage. */
    mov %cr2, %rax
    push %rax
    cld                         /* SysV requires DF=0; IRET restores saved DF. */
    mov %rsp, %rbp               /* Callee-saved anchor across stack alignment. */
    xor %r12d, %r12d             /* Zero means the GPR-only fast path. */
    xor %r13d, %r13d             /* Whether this entry must undo SWAPGS. */
    cmpq $256, 128(%rbp)
    je .Lsyscall_gs
    testb $3, 152(%rbp)
    jz .Lkernel_gs
    swapgs
    mov $1, %r13d
    jmp .Lgs_ready
.Lsyscall_gs:
    mov $1, %r13d                /* SYSCALL already swapped before the stack switch. */
    jmp .Lgs_ready
.Lkernel_gs:
    cmpq $2, 128(%rbp)
    je .Lparanoid_gs
    cmpq $8, 128(%rbp)
    je .Lparanoid_gs
    cmpq $18, 128(%rbp)
    jne .Lgs_ready
.Lparanoid_gs:
    /* Kernel CS alone is insufficient: an IST exception can interrupt the
     * exit window after SWAPGS. Arbitrary user GS (even a negative address)
     * makes sign tests unsafe. RDTSCP supplies our programmed CPU index. */
    rdtscp
    mov x86_cpu_bases(%rip), %rdi
    mov (%rdi,%rcx,8), %rdi
    mov $0xc0000101, %ecx
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    cmp %rdi, %rax
    je .Lgs_ready
    swapgs
    mov $1, %r13d
.Lgs_ready:
    /* Entry data and this code are supervisor-only in the restricted root.
     * No ordinary kernel data/stack is accessed before loading the full root. */
    mov %gs:32, %rax
    mov %cr3, %rdx
    cmp %rax, %rdx
    je .Lfull_root
    or %gs:48, %rax
    mov %rax, %cr3
.Lfull_root:
    clac
    testb $3, 152(%rbp)
    jz .Lthread_stack
    /* Fatal user-origin IST entries keep their emergency stack pair. */
    cmpq $2, 128(%rbp)
    je .Lthread_stack
    cmpq $8, 128(%rbp)
    je .Lthread_stack
    cmpq $18, 128(%rbp)
    je .Lthread_stack
    cmpq $256, 128(%rbp)
    je .Lactivate_thread_shadow
    mov %gs:72, %rax
    clrssbsy (%rax)              /* Release the entry token acquired by hardware. */
.Lactivate_thread_shadow:
    /* SYSCALL starts with SSP=0. No CALL occurs before this activation.
     * A user transition starts a fresh kernel call chain on its thread stack. */
    mov %gs:56, %rax
    mov %rax, %rdx
    or $1, %rdx
    wrssq %rdx, -8(%rax)
    rstorssp -8(%rax)
    mov $1, %eax
    incsspq %rax                 /* Discard the previous SSP, no continuation. */
    mov %rbp, %rsi
    mov %gs:24, %rdi
    sub $192, %rdi
    mov %rdi, %rbp
    mov $23, %ecx
    rep movsq
    mov %rbp, %rsp
.Lthread_stack:
    /* The handler's opt-in metadata chooses entry cost. Ordinary IRQ code
     * never touches SIMD; opted-in handlers need a full private state image. */
    cmpq $256, 128(%rbp)
    je .Lgeneral_handler
    mov %gs:0, %rax
    mov x86_handler_state_offset(%rip), %edx
    add %rdx, %rax
    mov 128(%rbp), %rcx          /* normalized vector */
    cmpb $0, (%rax,%rcx)
    je .Lgeneral_handler
    and $-16, %rsp
    mov %rbp, %rdi
    call x86_xstate_irq_check
    mov %rbp, %rsp
    mov x86_xstate_bytes(%rip), %eax
    sub %rax, %rsp
    and $-64, %rsp
    mov %rsp, %r12               /* Per-entry image, also on nested IST stacks. */
    mov %rsp, %rdi
    call x86_xstate_save_full
    lea x86_initial_xstate(%rip), %rdi
    call x86_xstate_restore      /* Clean x87/MXCSR/vector state for C++ handlers. */
    jmp .Ldispatch
.Lgeneral_handler:
    and $-16, %rsp
.Ldispatch:
    mov %rbp, %rdi
    call x86_interrupt_dispatch
    test %r12, %r12
    jz .Lstate_restored
    mov %r12, %rdi
    call x86_xstate_restore
.Lstate_restored:
    mov %rbp, %rdi

    /* Dispatch has already unwound nesting and completed hardware EOI.
     * A preempted frame remains on this thread's stack until it resumes here. */
    call x86_interrupt_return   /* IF remains clear; EOI/nesting already done. */
.Lrestore_gprs:
    test %r13d, %r13d
    jnz .Lrestore_user
    mov %rbp, %rsp
    jmp .Lpop_kernel
.Lrestore_user:
    mov %rbp, %rsp
    testb $3, 152(%rbp)
    jz .Lpop_swapped_kernel
    jmp .Lpop_user

/* First entry uses the same validated frame as IRQ and syscall return. */
.global x86_enter_user
.type x86_enter_user,@function
x86_enter_user:
    cli
    mov %rdi, %rsp
.Lpop_user:
    /* Copy the entire saved frame while the full root is installed. GPRs are
     * restored from this per-CPU stack only after switching to the user root. */
    mov %rsp, %rsi
    mov %gs:8, %rdi
    sub $192, %rdi
    mov %rdi, %rbp
    mov $23, %ecx
    cld
    rep movsq
    mov %rbp, %rsp
    setssbsy                    /* Entry token lives in both KPTI roots. */
    mov %gs:40, %rax
    mov %rax, %cr3
    .macro pop_frame
    add $8, %rsp                 /* CR2 snapshot */
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rbp
    pop %rbx
    pop %rdx
    pop %rcx
    pop %rax
    add $16, %rsp                /* vector and normalized error code */
    .endm
    pop_frame
    swapgs
    iretq
.Lpop_swapped_kernel:
    pop_frame
    swapgs
    iretq
.Lpop_kernel:
    pop_frame
    iretq

.section .rodata,"a"
.balign 8
.global interrupt_entries
interrupt_entries:
.macro entry number
    .quad interrupt_\number
.endm
.set vector, 0
.rept 256
    entry %vector
    .set vector, vector + 1
.endr
.section .note.GNU-stack,"",@progbits
