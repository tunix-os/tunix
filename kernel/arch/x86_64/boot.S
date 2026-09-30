/* GRUB Multiboot2 enters in protected mode even for our ELF64 image. */
.section .multiboot,"a"
.balign 8
header:
    .long 0xe85250d6
    .long 0                       /* i386 protected-mode handoff */
    .long header_end - header
    .long -(0xe85250d6 + (header_end - header))
    .short 4, 0                   /* console flags tag, required */
    .long 12
    .long 3                       /* console required, EGA text supported */
    .balign 8
    .short 0, 0                   /* end tag */
    .long 8
header_end:

.section .text.boot,"ax"
.code32
.global _start
.type _start, @function
_start:
    cli
    cld
    mov %eax, %ebp                /* save Multiboot2 magic */
    mov %ebx, %esi                /* save boot information address */
    mov $stack_top, %esp
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb unsupported_cpu
    mov $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz unsupported_cpu

    /* Identity-map the first GiB using 512 two-MiB pages. */
    mov $page_tables, %edi
    xor %eax, %eax
    mov $(3 * 4096 / 4), %ecx
    rep stosl
    mov $(pdpt + 3), %eax
    mov %eax, pml4
    mov $(page_directory + 3), %eax
    mov %eax, pdpt
    xor %ecx, %ecx
1:
    mov %ecx, %eax
    shl $21, %eax
    or $0x83, %eax               /* present, writable, huge page */
    mov %eax, page_directory(,%ecx,8)
    inc %ecx
    cmp $512, %ecx
    jne 1b

    mov %cr4, %eax
    or $(1 << 5), %eax           /* PAE */
    mov %eax, %cr4
    mov $pml4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx        /* EFER */
    rdmsr
    or $(1 << 8), %eax           /* long mode enable */
    wrmsr
    lgdt gdt_pointer
    mov %cr0, %eax
    or $(1 << 31), %eax          /* paging */
    mov %eax, %cr0
    ljmp $0x08, $long_mode

unsupported_cpu:
    movw $0x4f45, 0xb8000       /* red E in VGA text memory */
2:
    hlt
    jmp 2b

.code64
long_mode:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %eax, %eax
    mov %ax, %fs
    mov %ax, %gs
    mov $stack_top, %rsp         /* 16-byte alignment before call */
    mov %ebp, %edi               /* SysV: magic, info pointer */
    mov %esi, %esi               /* explicitly zero-extend the info pointer */
    xor %ebp, %ebp
    call kernel_main
3:
    cli
    hlt
    jmp 3b
.size _start, . - _start

.section .rodata,"a"
.balign 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff     /* 64-bit code */
    .quad 0x00cf92000000ffff     /* data */
gdt_end:
gdt_pointer:
    .short gdt_end - gdt - 1
    .long gdt

.section .bss,"aw",@nobits
.balign 4096
page_tables:
pml4: .skip 4096
pdpt: .skip 4096
page_directory: .skip 4096
.balign 16
stack_bottom: .skip 16384
stack_top:
.section .note.GNU-stack,"",@progbits
