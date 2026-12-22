/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.code64
/* All helpers use only caller-saved GPRs. Mode 3 uses compacted layout;
 * transient images never use modified-state skipping. */
.global x86_xstate_save_full
x86_xstate_save_full:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxsave

    /* Fresh stack images can contain arbitrary header bytes. Clear the whole
     * XSAVE header so reserved bits cannot later make XRSTOR fault. */
    movq $0, 512(%rdi)
    movq $0, 520(%rdi)
    movq $0, 528(%rdi)
    movq $0, 536(%rdi)
    movq $0, 544(%rdi)
    movq $0, 552(%rdi)
    movq $0, 560(%rdi)
    movq $0, 568(%rdi)
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    cmpl $3, x86_xstate_mode(%rip)
    je .Lxsavec
    xsave64 (%rdi)
    ret
.global x86_xstate_save

/* Persistent thread images are initialized and may retain unchanged bytes
     * under XSAVEOPT. Never use this shortcut for a fresh transient IRQ image. */
x86_xstate_save:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxsave
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    cmpl $3, x86_xstate_mode(%rip)
    je .Lxsavec
    cmpl $2, x86_xstate_mode(%rip)
    jne .Lxsave
    xsaveopt64 (%rdi)
    ret
.Lxsave:
    xsave64 (%rdi)
    ret
.Lxsavec:
    xsavec64 (%rdi)
    ret
.Lfxsave:
    fxsave64 (%rdi)
    xor %ecx, %ecx
    rdpkru
    mov %eax, 512(%rdi)
    ret
.global x86_xstate_restore

/* XRSTOR accepts either standard or compacted format from the image header.
     * The enabled mask/layout was validated on BSP and AP before use. */
x86_xstate_restore:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxrestore
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    xrstor64 (%rdi)
    ret
.Lfxrestore:
    fxrstor64 (%rdi)
    mov 512(%rdi), %eax
    xor %ecx, %ecx
    xor %edx, %edx
    wrpkru
    ret
.section .note.GNU-stack,"",@progbits
