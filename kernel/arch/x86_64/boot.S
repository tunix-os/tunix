/* GRUB Multiboot2 enters in protected mode even for our ELF64 image. */

/* The header is kept near the start of the ELF by linker.ld. GRUB requests
 * a memory map and a display descriptor, then hands magic/address in EAX/EBX. */
.section .multiboot,"a"
.balign 8
header:
    .long 0xe85250d6
    .long 0                       /* i386 protected-mode handoff */
    .long header_end - header
    .long -(0xe85250d6 + (header_end - header))
    .short 1, 0                   /* required information request */
    .long 12
    .long 6                      /* memory map */
    .balign 8
    .short 1, 1                   /* optional EFI memory attributes */
    .long 12
    .long 17
    .balign 8
    .short 4, 0                   /* console flags tag, required */
    .long 12
    .long 2                       /* EGA supported; early failures can use serial */
    .balign 8
    .short 5, 1                   /* optional RGB framebuffer preference */
    .long 20
#if TUNIX_DIAGNOSTIC_BOOT
    .long 800, 600, 32
#else
    .long 1920, 1080, 32
#endif
    .balign 8
    .short 0, 0                   /* end tag */
    .long 8
header_end:

.section .boot.text,"ax"
.code32
.global _start
.type _start, @function
_start:
    cli
    cld
    mov %eax, %ebp                /* save Multiboot2 magic */
    mov %ebx, %esi                /* save boot information address */

    /* A low physical stack is needed before paging exists. EBP/ESI retain
     * the Multiboot arguments while CPUID consumes EAX/EBX/ECX/EDX. */
    mov $bootstrap_stack_top, %esp
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb unsupported_cpu
    mov $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz unsupported_cpu

    /* Identity-map the first four GiB; Multiboot2 pointers are 32-bit. */
    mov $page_tables, %edi
    xor %eax, %eax
    mov $(7 * 4096 / 4), %ecx
    rep stosl
    mov $(pdpt + 3), %eax
    mov %eax, pml4
    mov $(high_pdpt + 3), %eax
    mov %eax, pml4 + 511 * 8
    mov $(page_directory + 3), %eax
    mov %eax, pdpt
    add $4096, %eax
    mov %eax, pdpt + 8
    add $4096, %eax
    mov %eax, pdpt + 16
    add $4096, %eax
    mov %eax, pdpt + 24
    mov $(page_directory + 3), %eax
    mov %eax, high_pdpt + 510 * 8
    xor %ecx, %ecx
1:
    mov %ecx, %eax
    shl $21, %eax
    or $0x83, %eax               /* present, writable, huge page */
    mov %eax, page_directory(,%ecx,8)
    inc %ecx
    cmp $2048, %ecx
    jne 1b


    /* PAE enables four-level paging; OSFXSR/OSXMMEXCPT permit legacy state.
     * Leave OSXSAVE/FSGSBASE clear until the C++ feature policy enables them. */
    mov %cr4, %eax
    and $~((1 << 18) | (1 << 16)), %eax
    or $((1 << 5) | (1 << 9) | (1 << 10)), %eax           /* PAE */
    mov %eax, %cr4
    mov $pml4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx        /* EFER */
    rdmsr
    or $(1 << 8), %eax           /* long mode enable */
    wrmsr
    lgdt gdt_pointer
    mov %cr0, %eax
    and $~((1 << 2) | (1 << 3)), %eax
    or $((1 << 1) | (1 << 5)), %eax
    or $(1 << 31), %eax          /* paging */
    mov %eax, %cr0

    /* The far jump reloads CS with the long-mode descriptor. Enabling paging
     * alone does not change the current code segment's execution mode. */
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

    /* The high mapping aliases the same RAM but gives C++ its linked addresses.
     * Runtime paging later removes the broad low identity mapping. */
    movabs $stack_top, %rsp      /* high-half runtime stack */
    fninit
    sub $8, %rsp
    movl $0x1f80, (%rsp)
    ldmxcsr (%rsp)
    add $8, %rsp
    /* Validate before any modern compiler-generated instructions. */

    /* Preserve the loader arguments across the generic admission call. Two
     * pushes keep the stack aligned for the SysV call boundary. */
    push %rsi
    push %rbp
    movabs $x86_validate_boot_cpu, %rax
    call *%rax
    pop %rbp
    pop %rsi
    mov %ebp, %edi               /* SysV: magic, info pointer */
    mov %esi, %esi               /* explicitly zero-extend the info pointer */
    xor %ebp, %ebp
    movabs $kernel_main, %rax
    call *%rax
3:
    cli
    hlt
    jmp 3b
.size _start, . - _start

.section .boot.rodata,"a"
.balign 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff     /* 64-bit code */
    .quad 0x00cf92000000ffff     /* data */
gdt_end:
gdt_pointer:
    .short gdt_end - gdt - 1
    .long gdt

.section .boot.bss,"aw",@nobits
.balign 4096
page_tables:
pml4: .skip 4096
pdpt: .skip 4096
page_directory: .skip 16384
high_pdpt: .skip 4096
.balign 16
bootstrap_stack: .skip 16384
bootstrap_stack_top:
.section .bss,"aw",@nobits
.balign 4096
.global stack_guard
stack_guard: .skip 4096
.global stack_bottom
stack_bottom: .skip 16384
.global stack_top
stack_top:
.section .note.GNU-stack,"",@progbits
