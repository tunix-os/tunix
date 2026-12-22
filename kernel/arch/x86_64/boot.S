/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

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
    mov $(9 * 4096 / 4), %ecx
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

    /* Stay on the fixed stack until both the contents and the mapping of
     * the high image have reached their final locations. */
    mov $bootstrap_stack_top, %esp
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

    mov 8(%rsp), %edi
    mov $boot_fixups_end, %esi
    movabs $x86_choose_layout, %rax
    call *%rax
    mov %rax, %r13                /* physical displacement */
    mov %rdx, %r12                /* virtual displacement */
    movabs $kernel_base, %rdi
    add %r12, (%rdi)
    sub %r13, (%rdi)

    /* Move the runtime image, including zero-initialized data. The selected
     * destination is disjoint from boot info, modules and the loaded ELF. */
    test %r13, %r13
    jz .Lfixups
    mov $kernel_load_start, %esi
    lea (%rsi,%r13), %rdi
    mov $kernel_phys_end, %ecx
    sub %esi, %ecx
    shr $3, %ecx
    rep movsq

.Lfixups:
    /* tools/kernel_relocs.py validates the type, range and width at link time.
     * The high bit encodes an eight-byte target. PC-relative sites don't move. */
    test %r12, %r12
    jnz .Lrelocate
    test %r13, %r13
    jz .Lruntime
    jmp .Lmap                      /* physical relocation only */
.Lrelocate:
    mov $boot_fixups, %esi
.Lnext:
    cmp $boot_fixups_end, %esi
    jae .Lmap
    lodsl
    btr $31, %eax
    jc .Lwide
    addl %r12d, (%r13,%rax)
    jmp .Lnext
.Lwide:
    addq %r12, (%r13,%rax)
    jmp .Lnext

.Lmap:
    /* Separate temporary high mappings from the loader's identity map.
     * Map the fixed VGA alias plus the slid image at 2 MiB granularity. */
    movl $0x83, runtime_directory
    mov $runtime_directory, %edi
    lea kernel_load_start(%r12), %rax
    shr $18, %rax                 /* (offset / 2 MiB) * sizeof(PDE) */
    add %rax, %rdi
    lea kernel_load_start(%r13), %eax
    or $0x83, %eax
    mov $kernel_phys_end, %ecx
    sub $kernel_load_start, %ecx
    add $0x1fffff, %ecx
    shr $21, %ecx
.Ldirectory:
    stosq
    add $0x200000, %eax
    loop .Ldirectory
    movl $(runtime_directory + 3), high_pdpt + 510 * 8
    movl $(runtime_directory + 4096 + 3), high_pdpt + 511 * 8
    mov $pml4, %eax
    mov %rax, %cr3
.Lruntime:
    pop %rbp
    pop %rsi
    mov %ebp, %edi               /* SysV: magic, info pointer */
    mov %esi, %esi               /* explicitly zero-extend the info pointer */
    xor %ebp, %ebp
    movabs $stack_top, %rsp
    add %r12, %rsp
    movabs $kernel_main, %rax
    add %r12, %rax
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
runtime_directory: .skip 8192
.balign 16
bootstrap_stack: .skip 16384
bootstrap_stack_top:
.section .rodata,"a"
.balign 8
.global kernel_base
.type kernel_base, @object
kernel_base: .quad 0xffffffff80000000
.size kernel_base, 8
.section .bss,"aw",@nobits
.balign 4096
.global stack_guard
stack_guard: .skip 4096
.global stack_bottom
stack_bottom: .skip 16384
.global stack_top
stack_top:
.section .note.GNU-stack,"",@progbits
