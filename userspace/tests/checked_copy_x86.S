/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.text
.global checked_copy_pku
.type checked_copy_pku,@function
checked_copy_pku:
    endbr64
    mov %rcx, %r8
    /* Push both normal and CET return addresses BEFORE denying stack writes. */
    call .Lrestricted
    mov %rax, %r9
    xor %eax, %eax
    xor %ecx, %ecx
    xor %edx, %edx
    wrpkru
    lfence
    mov %r9, %rax
    ret
.Lrestricted:
    mov %rdx, %r10
    mov $2, %eax
    xor %ecx, %ecx
    xor %edx, %edx
    wrpkru
    lfence
    mov %r10, %rdx
    /* Tail call keeps CET balanced; return reads the now read-only stack. */
    jmp *%r8
.size checked_copy_pku, .-checked_copy_pku
.section .note.GNU-stack,"",@progbits
