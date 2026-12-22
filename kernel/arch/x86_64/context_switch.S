/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.code64
.global x86_switch_context
.type x86_switch_context,@function
x86_switch_context:
    /* IF clear. The complete interrupted frame, if any, remains on its stack.
     * Context = { stack, image, fs_base, inactive_user_gs_base, cr3, user_ssp, kernel_ssp }. */
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, (%rdi)
    mov %cr3, %rax
    mov %rax, 32(%rdi)

    /* Keep old/new context pointers in callee-saved registers across helper
     * calls. Caller-saved GPRs are already represented by the suspended frame. */
    mov %rdi, %r12
    mov %rsi, %r13
    sub $8, %rsp
    mov 8(%r12), %rdi
    call x86_xstate_save
    cmpl $0, x86_fsgsbase(%rip)
    je 1f
    rdfsbase %rax
    jmp 2f
1:  mov $0xc0000100, %ecx
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
2:  mov %rax, 16(%r12)
    mov $0xc0000102, %ecx       /* Kernel GS remains the CPU-local pointer. */
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    mov %rax, 24(%r12)

    mov $0x6a7, %ecx           /* User SSP captured by SYSCALL/interrupt entry. */
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    mov %rax, 40(%r12)
    mov 40(%r13), %rax
    mov %rax, %rdx
    shr $32, %rdx
    mov $0x6a7, %ecx
    wrmsr

    /* Restore the destination's TLS bases before resuming its saved stack.
     * Inactive user GS uses its MSR; active kernel GS must remain CPU-local. */
    mov 16(%r13), %rax
    cmpl $0, x86_fsgsbase(%rip)
    je 3f
    wrfsbase %rax
    jmp 4f
3:  mov %rax, %rdx
    shr $32, %rdx
    mov $0xc0000100, %ecx
    wrmsr
4:  mov 24(%r13), %rax
    mov %rax, %rdx
    shr $32, %rdx
    mov $0xc0000102, %ecx
    wrmsr
    mov 8(%r13), %rdi
    call x86_xstate_restore

    /* Every process shares the supervisor half, including both switch stacks.
     * Scheduling flushes tag 0; only the isolated entry trampoline uses no-flush. */
    mov 32(%r13), %rax
    mov %rax, %gs:32
    mov %cr3, %rdx
    cmp %rdx, %rax
    je 5f
    mov %rax, %cr3
5:

    /* The final stack swap resumes the destination's saved return address.
     * Do not access the old stack after this point. */
    rdsspq %rax
    sub $8, %rax
    mov %rax, 48(%r12)
    mov 48(%r13), %rax
    rstorssp (%rax)
    saveprevssp
    mov (%r13), %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size x86_switch_context, .-x86_switch_context
/* Start a fresh, nonreturning kernel continuation after stack/table setup.
 * Never return through call frames created before supervisor CET was enabled. */
.global x86_cet_start
.type x86_cet_start,@function
x86_cet_start:
    cli
    mov %rdi, %r8
    mov %rsi, %r9
    mov %gs:56, %rax
    mov %rax, %rdx
    shr $32, %rdx
    mov $0x6a4, %ecx
    wrmsr
    mov $3, %eax                 /* SH_STK_EN and privileged WRSS helpers. */
    xor %edx, %edx
    mov $0x6a2, %ecx
    wrmsr
    setssbsy
    movq $1, %gs:64
    mov %gs:72, %rax
    mov %rax, %rdx
    shr $32, %rdx
    mov $0x6a4, %ecx
    wrmsr
    mov %r9, %rdi
    jmp *%r8
.size x86_cet_start, .-x86_cet_start
.section .note.GNU-stack,"",@progbits
