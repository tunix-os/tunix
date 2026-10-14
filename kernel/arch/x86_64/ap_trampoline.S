/* Copied into reserved physical 0x8000. All early addresses are explicit;
 * no linker relocations depend on the final high-half location of this blob. */
.section .rodata.ap_trampoline,"a"
.balign 16
.global ap_trampoline_start, ap_trampoline_end
ap_trampoline_start:

/* A SIPI starts execution in real mode at physical 0x8000. The BSP fills
 * the shared parameter block at 0x8e00 before starting this AP. */
.code16
    cli
    cld
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lgdtl 0x8000 + (ap_gdtr - ap_trampoline_start)
    mov %cr4, %eax
    and $~((1 << 18) | (1 << 16)), %eax
    or $((1 << 5) | (1 << 9) | (1 << 10)), %eax
    mov %eax, %cr4

    /* Parameter slots: temporary CR3, runtime CR3, stack, CpuLocal pointer,
     * and secondary_main address. The temporary root fits in 32 bits. */
    movl 0x8e00, %eax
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
    ljmpl $8, $(0x8000 + ap_long - ap_trampoline_start)
.code64
ap_long:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %eax, %eax
    mov %ax, %fs
    mov %ax, %gs

    /* Long mode can now load the full runtime CR3 and high-half stack. Keep
     * the trampoline identity leaf until every AP completes startup. */
    mov 0x8e08, %rax
    mov %rax, %cr3
    mov 0x8e10, %rsp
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
    mov 0x8e18, %rdi
    mov 0x8e20, %rax
    xor %ebp, %ebp
    jmp *%rax
.balign 8
ap_gdt:
    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff
ap_gdtr:
    .word 23
    .long 0x8000 + (ap_gdt - ap_trampoline_start)
ap_trampoline_end:
.section .note.GNU-stack,"",@progbits
