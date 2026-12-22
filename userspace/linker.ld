/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); rodata PT_LOAD FLAGS(4); data PT_LOAD FLAGS(6); property PT_GNU_PROPERTY FLAGS(4); tls PT_TLS FLAGS(4); }
SECTIONS {
    . = 0x400000;
    .text : { *(.text .text.*) } :text
    . = ALIGN(4096);
    .note.gnu.property : { *(.note.gnu.property) } :rodata :property
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .tdata : { *(.tdata .tdata.*) } :data :tls
    .tbss : { *(.tbss .tbss.*) } :data :tls
    .bss : { *(.bss .bss.*) *(COMMON) } :data
    .init_array : { *(.init_array .init_array.*) } :data
    ASSERT(SIZEOF(.init_array) == 0, "Userspace constructors require runtime support")
    /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) }
}
