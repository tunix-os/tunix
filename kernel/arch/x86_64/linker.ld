/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

/* Separate load segments describe intended boot/runtime permissions. The
 * runtime page-table builder enforces page-granular write/NX protection. */
PHDRS
{
    boot PT_LOAD FLAGS(5);
    boot_data PT_LOAD FLAGS(6);
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
    fixups PT_LOAD FLAGS(4);
}
KERNEL_BASE = 0xffffffff80000000;
SECTIONS
{
    . = 1M;
    kernel_phys_start = .;
    .boot : {
        KEEP(*(.multiboot))
        *(.boot.text) *(.boot.rodata)
    } :boot
    .boot.bss : ALIGN(4K) { *(.boot.bss) } :boot_data
    . = ALIGN(4K);

    /* Keep load addresses physical while linking runtime code in the high
     * half. The bootstrap maps these virtual addresses to the same RAM. */
    bootstrap_end = ABSOLUTE(.);
    /* Give the runtime image its own 2 MiB leaf even at slide zero. This
     * leaves the high VGA alias independent of physical placement. The
     * alignment gap stays outside both reservations. */
    . = ALIGN(2M);
    kernel_load_start = ABSOLUTE(.);
    . += KERNEL_BASE;
    kernel_start = .;
    kernel_text_start = .;
    entry_text_start = .;
    .entry.text : AT(ADDR(.entry.text) - KERNEL_BASE) { *(.entry.text) } :text
    . = ALIGN(4K);
    entry_text_end = .;
    .text : AT(ADDR(.text) - KERNEL_BASE) { *(.text .text.*) } :text
    . = ALIGN(4K);
    kernel_text_end = .;
    kernel_rodata_start = .;
    .rodata : AT(ADDR(.rodata) - KERNEL_BASE) { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4K);
    kernel_rodata_end = .;
    entry_data_start = .;
    .entry.data : AT(ADDR(.entry.data) - KERNEL_BASE) { *(.entry.data) } :data
    . = ALIGN(4K);
    entry_data_end = .;
    .data : AT(ADDR(.data) - KERNEL_BASE) { *(.data .data.*) } :data

    /* No hosted startup runs constructors. Reject accidental static dynamic
     * initialization at link time; kernel initialization must be explicit. KEEP
     * prevents --gc-sections from hiding these unsupported constructors. */
    .init_array : AT(ADDR(.init_array) - KERNEL_BASE) { KEEP(*(.init_array .init_array.*)) } :data
    ASSERT(SIZEOF(.init_array) == 0, "Global constructors are not supported; use explicit initialization")
    .bss ALIGN(4K) : AT(ADDR(.bss) - KERNEL_BASE) { *(COMMON) *(.bss .bss.*) } :data
    . = ALIGN(4K);
    kernel_end = .;
    kernel_phys_end = kernel_end - KERNEL_BASE;
    ASSERT(kernel_phys_end < 1024M, "Kernel exceeds bootstrap mapping")
    /* The fixups are read through the identity map once, then reclaimed.
     * Keep them beyond .bss so their size cannot perturb the linked image. */
    .fixups : AT(ADDR(.fixups) - KERNEL_BASE) {
        LONG(0)
        KEEP(*(.boot.fixups))
    } :fixups
    boot_fixups = ABSOLUTE(kernel_phys_end + 4);
    boot_fixups_end = ABSOLUTE(kernel_phys_end + SIZEOF(.fixups));
    ASSERT(boot_fixups_end < 1024M, "Fixups exceed bootstrap mapping")
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
