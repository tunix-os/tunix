/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.code64
.global x86_interrupt_roundtrip_test
.type x86_interrupt_roundtrip_test, @function
x86_interrupt_roundtrip_test:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    push %rsp
    mov $1, %rax
    mov $2, %rcx
    mov $3, %rdx
    mov $4, %rbx
    mov $5, %rbp
    mov $6, %rsi
    mov $7, %rdi
    mov $8, %r8
    mov $9, %r9
    mov $10, %r10
    mov $11, %r11
    mov $12, %r12
    mov $13, %r13
    mov $14, %r14
    mov $15, %r15
    std
    stc
    int $0xf0
    pushfq
    cld
.macro check reg, value
    cmp $\value, %\reg
    jne 1f
.endm
    check rax, 1
    check rcx, 2
    check rdx, 3
    check rbx, 4
    check rbp, 5
    check rsi, 6
    check rdi, 7
    check r8, 8
    check r9, 9
    check r10, 10
    check r11, 11
    check r12, 12
    check r13, 13
    check r14, 14
    check r15, 15
    mov (%rsp), %rax
    and $0x401, %eax            /* CF and DF survived IRETQ. */
    cmp $0x401, %eax
    jne 1f
    lea 16(%rsp), %rax
    cmp 8(%rsp), %rax           /* Original RSP survived hardware alignment. */
    jne 1f
    mov $1, %eax
    jmp 2f
1:  xor %eax, %eax
2:  add $16, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size x86_interrupt_roundtrip_test, . - x86_interrupt_roundtrip_test

.global x86_ist_roundtrip_test
.type x86_ist_roundtrip_test, @function
x86_ist_roundtrip_test:
    int $2
.global x86_nmi_probe_return
x86_nmi_probe_return:
    int $18
.global x86_mc_probe_return
x86_mc_probe_return:
    /* Simulate the exit window: kernel CS, inactive kernel GS, NMI IST.
     * The paranoid entry must restore CPU GS and undo only its own swap. */
    swapgs
    int $2
.global x86_swapgs_probe_return
x86_swapgs_probe_return:
    swapgs
    ret
.size x86_ist_roundtrip_test, . - x86_ist_roundtrip_test

#ifdef TUNIX_INTERRUPT_FAULT_TEST
.global x86_interrupt_fault_test
.type x86_interrupt_fault_test, @function
x86_interrupt_fault_test:
#if TUNIX_INTERRUPT_FAULT_TEST == 1
    /* A real #PF cannot push its frame on this unmapped stack. Delivery then
       raises #DF, which must use IST1 rather than triple-fault/reset. */
    lea stack_guard + 4096(%rip), %rsp
    pushq $0
#elif TUNIX_INTERRUPT_FAULT_TEST == 2
    mov $0xffff, %eax
    mov %ax, %ds                /* Real #GP with a hardware error code. */
#elif TUNIX_INTERRUPT_FAULT_TEST == 3
    ud2                        /* Exception without a hardware error code. */
#elif TUNIX_INTERRUPT_FAULT_TEST == 4
    int $0xf1                  /* An unregistered vector must fail closed. */
#else
#error Unknown TUNIX_INTERRUPT_FAULT_TEST
#endif
    ud2
.size x86_interrupt_fault_test, . - x86_interrupt_fault_test
#endif
#ifdef TUNIX_CET_FAULT_TEST
.global x86_cet_fault_test
x86_cet_fault_test:
#if TUNIX_CET_FAULT_TEST == 1
    xorq $8, (%rsp)
    ret
#elif TUNIX_CET_FAULT_TEST == 2
    rdsspq %rax
    movq $0, (%rax)
#elif TUNIX_CET_FAULT_TEST == 3
    movq $0, (%rdi)
#elif TUNIX_CET_FAULT_TEST == 4
    lea 9(%rdi), %rax
    wrssq %rax, (%rdi)           /* Valid restore token at the lowest stack word. */
    rstorssp (%rdi)
    call .Lcet_overflow          /* Shadow push hits the lower guard. */
.Lcet_overflow:
#endif
    ud2
#endif
.section .note.GNU-stack,"",@progbits
