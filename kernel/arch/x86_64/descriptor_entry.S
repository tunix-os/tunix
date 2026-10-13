.section .text,"ax"
.code64
.global x86_load_gdt
.type x86_load_gdt, @function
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
    mov $0x28, %ax
    ltr %ax
    ret
.size x86_load_gdt, . - x86_load_gdt
.section .note.GNU-stack,"",@progbits
