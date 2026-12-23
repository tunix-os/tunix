/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* Non-yielding live-register test. No C++ calls in the rendezvous loop:
 * two threads on each CPU can finish only if hardware interrupts preempt them. */
#if TUNIX_SELF_TESTS
.section .text,"ax"
.code64
.global x86_simd_probe
.type x86_simd_probe,@function
x86_simd_probe:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    sub $8, %rsp
    mov %rdi, %r12
    mov 48(%r12), %rax
    xor %edx, %edx
    mov $0xc0000100, %ecx
    wrmsr
    mov 56(%r12), %rax
    xor %edx, %edx
    mov $0xc0000102, %ecx
    wrmsr
    mov (%r12), %rdi
    call x86_xstate_restore
    cmpq $0, 64(%r12)
    jne .Lmmx
    fld1
    fldpi
    faddp
    jmp .Lvectors
.Lmmx:
    mov 48(%r12), %rax
    movq %rax, %mm0
    inc %rax
    movq %rax, %mm1
    inc %rax
    movq %rax, %mm2
    inc %rax
    movq %rax, %mm3
    inc %rax
    movq %rax, %mm4
    inc %rax
    movq %rax, %mm5
    inc %rax
    movq %rax, %mm6
    inc %rax
    movq %rax, %mm7
    inc %rax
    paddq %mm1, %mm0

/* Each operation changes live architectural state before the expected
 * snapshot. AVX/AVX-512 instructions execute only for enabled components. */
.Lvectors:
    paddq %xmm1, %xmm0
    addpd %xmm3, %xmm2
    testq $4, 40(%r12)
    jz .Lcapture
    vaddpd %ymm5, %ymm4, %ymm4
    btq $32, 40(%r12)
    jnc .Lwide
    vpaddq %ymm7, %ymm6, %ymm6
.Lwide:
    testq $0x80, 40(%r12)
    jz .Lcapture
    vpxord %zmm9, %zmm8, %zmm8
    kxorw %k2, %k1, %k1
.Lcapture:
    mov 8(%r12), %rdi
    call x86_xstate_save_full
    /* Hash while the full register pattern is live, including upper lanes.
     * Both the SHA and page-pattern leaves must preserve the whole image. */
    call x86_kernel_simd_probe
    mov $0x12345678, %r8
    mov $0x23456789, %r9
    mov $0x3456789a, %r10
    mov $0x456789ab, %r11
    mov 24(%r12), %r13
    mov 32(%r12), %r14
    mov $16, %r15
    int $0xf4

/* Neither peer explicitly yields in this rendezvous. Timer-driven
 * preemption must preserve GPRs, vectors, x87/MMX, and TLS for progress. */
.Lround:
    btq $33, 40(%r12)
    jnc .Lstay
    int $0xf6                  /* Force a remote IRQ-return migration. */
.Lstay:
    lock incq (%r14)
    mov (%r14), %rax
.Lwait:
    pause
    cmp %rax, (%r13)
    jb .Lwait
    dec %r15
    jnz .Lround
    xor %ebx, %ebx
    cmp $0x12345678, %r8
    jne .Lcapture_result
    cmp $0x23456789, %r9
    jne .Lcapture_result
    cmp $0x3456789a, %r10
    jne .Lcapture_result
    cmp $0x456789ab, %r11
    jne .Lcapture_result
    mov $0xc0000100, %ecx
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    cmp 48(%r12), %rax
    jne .Lcapture_result
    mov $0xc0000102, %ecx
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    cmp 56(%r12), %rax
    jne .Lcapture_result
    mov $1, %ebx
.Lcapture_result:
    mov 16(%r12), %rdi
    call x86_xstate_save_full
    lea x86_initial_xstate(%rip), %rdi
    call x86_xstate_restore
    /* Test workers enter with the canonical clean environment and zero TLS. */
    xor %eax, %eax
    xor %edx, %edx
    mov $0xc0000100, %ecx
    wrmsr
    mov $0xc0000102, %ecx
    wrmsr
    mov %ebx, %eax
    add $8, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size x86_simd_probe, .-x86_simd_probe
#endif
.section .note.GNU-stack,"",@progbits
