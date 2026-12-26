/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* ELF headers are at offset zero. The clock page and optional per-CPU
   extensions follow this page, under distinct read-only, NX mappings. */
PHDRS
{
    code PT_LOAD FILEHDR PHDRS FLAGS(5);
    notes PT_NOTE FLAGS(4);
    property 0x6474e553 FLAGS(4);
    dynamic PT_DYNAMIC FLAGS(4);
    stack PT_GNU_STACK FLAGS(6);
}
SECTIONS
{
    . = SIZEOF_HEADERS;
    .note.gnu.property : { *(.note.gnu.property) } :code :notes :property
    .hash : { *(.hash) } :code
    .gnu.hash : { *(.gnu.hash) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .gnu.version : { *(.gnu.version) }
    .gnu.version_d : { *(.gnu.version_d) }
    .dynamic : { *(.dynamic) } :code :dynamic
    .text : { *(.text*) } :code
    .rodata : { *(.rodata*) }
    .forbidden : { *(.data* .bss* .got* .plt* .rela* .init* .fini*) }
    ASSERT(SIZEOF(.forbidden) == 0, "vDSO must be immutable and relocation-free")
    ASSERT(. <= 4096, "vDSO overlaps clock publication")
    HIDDEN(clock_publication = 4096);
    /DISCARD/ : { *(.comment .eh_frame* .note.GNU-stack) }
}
VERSION
{
    LINUX_2.6 {
        global: __vdso_clock_gettime; __vdso_gettimeofday; __vdso_time; __vdso_getcpu;
        local: *;
    };
}
