/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.global _start
_start:
    xor %ebp, %ebp
    mov %rsp, %r12
    mov %rdx, %r13
    mov %rcx, %r14
    mov %rsp, %rdi
    and $-16, %rsp
    call __tunix_early_start
    mov %r12, %rdi
    call __tunix_thread_startup
    test %r13, %r13
    jz .Lstatic
    mov %r13, %rdi
    call atexit
    call *%r14
    jmp .Lmain
.Lstatic:
    # Dynamic images receive interpreter callbacks. In static PIEs ld supplies
    # the bounds directly. Legacy embedded links have empty (weak) ranges.
    lea __fini_array_start(%rip), %r13
    lea __fini_array_end(%rip), %r14
    cmp %r13, %r14
    je .Lpreinit
    lea .Lfinish(%rip), %rdi
    call atexit
.Lpreinit:
    lea __preinit_array_start(%rip), %r13
    lea __preinit_array_end(%rip), %r14
    call .Linit_range
    lea __init_array_start(%rip), %r13
    lea __init_array_end(%rip), %r14
    call .Linit_range
.Lmain:
    mov (%r12), %rdi
    lea 8(%r12), %rsi
    lea 16(%r12,%rdi,8), %rdx
    call main
    mov %eax, %edi
    call exit
    ud2

.Linit_range:
    sub $8, %rsp
.Lnext_init:
    cmp %r14, %r13
    je .Linit_done
    call *(%r13)
    add $8, %r13
    jmp .Lnext_init
.Linit_done:
    add $8, %rsp
    ret

.Lfinish:
    push %r13
    push %r14
    sub $8, %rsp
    lea __fini_array_start(%rip), %r13
    lea __fini_array_end(%rip), %r14
.Lnext_fini:
    cmp %r13, %r14
    je .Lfini_done
    sub $8, %r14
    call *(%r14)
    jmp .Lnext_fini
.Lfini_done:
    add $8, %rsp
    pop %r14
    pop %r13
    ret

.weak __preinit_array_start, __preinit_array_end, __init_array_start, __init_array_end
.weak __fini_array_start, __fini_array_end
.hidden __preinit_array_start, __preinit_array_end, __init_array_start, __init_array_end
.hidden __fini_array_start, __fini_array_end

.section .note.GNU-stack,"",@progbits
