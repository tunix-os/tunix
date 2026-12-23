/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/*
 * Test [rdi, rsi) against the repeated 64-bit word in rdx. The caller
 * supplies a nonempty multiple of 128 resident bytes, with preemption
 * disabled. Use legacy integer SSE only. No upper vector lanes, opmasks
 * or MXCSR change, and an interrupt sees a valid architectural image.
 */
.section .text.x86_page_pattern,"ax"
.global x86_page_pattern
.type x86_page_pattern,@function
x86_page_pattern:
    sub $72, %rsp
    .irp n,0,1,2,3
    movdqa %xmm\n, 16*\n(%rsp)
    .endr
    movq %rdx, %xmm0
    punpcklqdq %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    .balign 16
.Lscan:
    /* Keep two independent chains. On a match both are still zero at
     * the next iteration, so we can leave as soon as any bit differs. */
    .irp n,0,32,64,96
    movdqu \n(%rdi), %xmm3
    pxor %xmm0, %xmm3
    por %xmm3, %xmm1
    movdqu 16+\n(%rdi), %xmm3
    pxor %xmm0, %xmm3
    por %xmm3, %xmm2
    .endr
    por %xmm1, %xmm2
    ptest %xmm2, %xmm2
    jnz .Ldone
    add $128, %rdi
    cmp %rsi, %rdi
    jne .Lscan
.Ldone:
    sete %al
    /* Retire the saved caller state on both success and mismatch. */
    pxor %xmm0, %xmm0
    .irp n,1,2,3
    movdqa 16*\n(%rsp), %xmm\n
    movdqa %xmm0, 16*\n(%rsp)
    .endr
    movdqa (%rsp), %xmm0
    movq $0, (%rsp)
    movq $0, 8(%rsp)
    add $72, %rsp
    ret
.size x86_page_pattern, .-x86_page_pattern
.section .note.GNU-stack,"",@progbits
