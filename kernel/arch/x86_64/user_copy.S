/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* Immutable position-independent CPL3 helper, copied into a dedicated RX page.
 * No relocations or kernel addresses may occur inside this symbol interval. */
.section .rodata.user_copy,"a",@progbits
.balign 16
.global user_copy_start, user_copy_instruction, user_copy_recovery, user_copy_end
user_copy_start:
    endbr64
    mov %rdx, %rcx
    test %rcx, %rcx
    jz user_copy_recovery
    /* Validate both full ranges without overflowing their end addresses. */
    cmp $0x10000, %rdi
    jb user_copy_recovery
    cmp $0x10000, %rsi
    jb user_copy_recovery
    movabs $0x00007ffffffff000, %rax
    sub %rdi, %rax
    jb user_copy_recovery
    cmp %rdx, %rax
    jb user_copy_recovery
    movabs $0x00007ffffffff000, %rax
    sub %rsi, %rax
    jb user_copy_recovery
    cmp %rdx, %rax
    jb user_copy_recovery
    cld
user_copy_instruction:
    rep movsb
user_copy_recovery:
    mov %rcx, %rax
    ret
/* The same protected helper page publishes an uncontended robust unlock.
 * The kernel can recognize the precise post-CAS instruction if an exception
 * or signal stops the thread before it clears its pending marker. */
.global user_robust_unlock
.global user_robust_cas_done
.global user_robust_clear
user_robust_unlock:
    endbr64
    mov %rdx, %rax
    lock cmpxchgq %rcx, (%rdi)
user_robust_cas_done:
    jne 1f
user_robust_clear:
    movq $0, (%rsi)
    mov $1, %eax
    ret
1:
    xor %eax, %eax
    ret
user_copy_end:
.section .note.GNU-stack,"",@progbits
