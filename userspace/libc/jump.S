/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

#include "../../include/tunix/jump.h"

.section .text,"ax"
.global setjmp, _setjmp, sigsetjmp
.type setjmp,@function
.type _setjmp,@function
.type sigsetjmp,@function
setjmp:
_setjmp:
    xor %esi, %esi
sigsetjmp:
    mov %rbx, 0(%rdi)
    mov %rbp, 8(%rdi)
    mov %r12, 16(%rdi)
    mov %r13, 24(%rdi)
    mov %r14, 32(%rdi)
    mov %r15, 40(%rdi)
    lea 8(%rsp), %rax
    mov %rax, 48(%rdi)
    mov (%rsp), %rax
    mov %rax, 56(%rdi)
    rdsspq %rax
    add $8, %rax
    mov %rax, 64(%rdi)
    movq $0, 72(%rdi)
    movq $0, 80(%rdi)
    test %esi, %esi
    jz .Lsaved
    mov %rdi, %r8
    lea 72(%rdi), %rdx
    xor %esi, %esi
    xor %edi, %edi
    mov $8, %r10d
    mov $14, %eax /* sigprocmask: query only, no temporary mask change. */
    syscall
    test %rax, %rax
    jnz .Lbad_jump
    movq $TU_JUMP_MASK, 80(%r8)
.Lsaved:
    xor %eax, %eax
    ret

.global longjmp, _longjmp, siglongjmp
.type longjmp,@function
.type _longjmp,@function
.type siglongjmp,@function
longjmp:
_longjmp:
siglongjmp:
    mov %esi, %edx
    mov %rdi, %rsi
    mov $TU_ARCH_JUMP, %edi
    mov $158, %eax
    syscall /* Success resumes the saved continuation directly. */
.Lbad_jump:
    ud2
.section .note.GNU-stack,"",@progbits
