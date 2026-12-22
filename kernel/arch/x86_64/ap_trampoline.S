/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* Copied into a firmware-map-validated low page. The BSP patches the GDT
 * base and far-jump target; all real-mode data references are CS-relative. */
.section .rodata.ap_trampoline,"a"
.balign 16
.global ap_trampoline_start, ap_trampoline_end
ap_trampoline_start:

/* SIPI establishes CS=page>>4. Parameter slots begin at page offset 0xe00. */
.code16
    cli
    cld
    mov %cs, %ax
    movzwl %ax, %ebx
    shl $4, %ebx
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lgdtl (ap_trampoline_gdtr - ap_trampoline_start)
    mov %cr4, %eax
    and $~((1 << 18) | (1 << 16)), %eax
    or $((1 << 5) | (1 << 9) | (1 << 10)), %eax
    mov %eax, %cr4

    /* Parameter slots: temporary CR3, runtime CR3, stack, CpuLocal pointer,
     * and secondary_main address. The temporary root fits in 32 bits. */
    movl 0xe00, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $((1 << 8) | (1 << 11)), %eax
    wrmsr
    mov %cr0, %eax
    and $~((1 << 2) | (1 << 3)), %eax
    or $((1 << 1) | (1 << 5)), %eax
    or $((1 << 31) | (1 << 16) | 1), %eax
    mov %eax, %cr0
    .byte 0x66, 0xea             /* ljmpl ptr16:32 */
.global ap_trampoline_target
ap_trampoline_target:
    .long 0                     /* BSP patches physical long-mode target */
    .word 8
.code64
.global ap_trampoline_long
ap_trampoline_long:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %eax, %eax
    mov %ax, %fs
    mov %ax, %gs

    /* Long mode can now load the full runtime CR3 and high-half stack. Keep
     * the trampoline identity leaf until every AP completes startup. */
    mov 0xe08(%rbx), %rax
    mov %rax, %cr3
    mov 0xe10(%rbx), %rsp
    fninit
    sub $8, %rsp
    movl $0x1f80, (%rsp)
    ldmxcsr (%rsp)
    add $8, %rsp

    /* Align the validation call while retaining the final AP C++ entry stack
     * shape. No modern compiler-generated code precedes CPU admission. */
    sub $8, %rsp
    movabs $x86_validate_boot_cpu, %rax
    call *%rax
    add $8, %rsp
    mov 0xe18(%rbx), %rdi
    mov 0xe20(%rbx), %rax
    xor %ebp, %ebp
    jmp *%rax
.balign 8
.global ap_trampoline_gdt
ap_trampoline_gdt:
    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff
.global ap_trampoline_gdtr
ap_trampoline_gdtr:
    .word 23
    .long 0                     /* BSP patches physical GDT base */
ap_trampoline_end:
.section .note.GNU-stack,"",@progbits
