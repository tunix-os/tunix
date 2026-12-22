/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.global __signal_restorer
__signal_restorer:
    mov $15, %eax
    syscall
    ud2

.global __tunix_async_cancel_entry
.hidden __tunix_async_cancel_entry
.hidden __tunix_async_cancel
__tunix_async_cancel_entry:
    /* Preserve the interrupted red zone and use a genuine CET CALL. */
    sub $128, %rsp
    and $-16, %rsp
    cld
    call __tunix_async_cancel
    ud2

.global __clone_raw
__clone_raw:
    xor %eax, %eax
    jmp .Lclone_entry

.global __tunix_clone_scheduled
.hidden __tunix_clone_scheduled
__tunix_clone_scheduled:
    mov 16(%rsp), %rax
.Lclone_entry:
    /* fn, top, flags, argument, ptid, tls, ctid -> raw clone arguments.
     * The child resumes on its supplied stack, without a C++ call frame. */
    test %rdi, %rdi
    jz .Lbad_clone
    test %rsi, %rsi
    jz .Lbad_clone
    sub $16, %rsi
    mov %rdi, (%rsi)
    mov %rcx, 8(%rsi)
    mov %edx, %edi
    mov %r8, %rdx
    mov 8(%rsp), %r10
    mov %r9, %r8
    mov %rax, %r9
    mov $56, %eax
    syscall
    test %rax, %rax
    jz .Lclone_child
    ret
.Lclone_child:
    pop %rax
    pop %rdi
    call *%rax
    mov %eax, %edi
    mov $60, %eax
    syscall
    ud2
.Lbad_clone:
    mov $-22, %rax
    ret
.section .note.GNU-stack,"",@progbits
