/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.code64
.global x86_load_gdt
.type x86_load_gdt, @function

/* LGDT replaces the table, not cached segment state. A far return reloads
 * CS, then data selectors and TR are refreshed from this CPU's descriptors. */
x86_load_gdt:
    lgdt (%rdi)
    pushq $0x08
    lea 1f(%rip), %rax
    pushq %rax
    lretq
1:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %eax, %eax
    mov %ax, %fs
    mov %ax, %gs
    lldt %ax

    /* LTR loads this CPU's TSS and marks its descriptor busy. GS base is
     * installed by initialize_cpu_local after these selector reloads. */
    mov $0x28, %ax
    ltr %ax
    ret
.size x86_load_gdt, . - x86_load_gdt
.section .note.GNU-stack,"",@progbits
