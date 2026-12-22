/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.global _start
_start:
    mov %rsp, %r12
    mov %rsp, %rdi
    and $-16, %rsp
    call link_image
    mov %r12, %rsp
    xor %ebp, %ebp
    lea initialize_image(%rip), %rcx
    lea finish_image(%rip), %rdx
    jmp *%rax
.section .note.GNU-stack,"",@progbits
