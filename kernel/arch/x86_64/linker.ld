OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 1M;
    .text : ALIGN(4K) {
        KEEP(*(.multiboot))
        *(.text.boot)
        *(.text .text.*)
    } :text
    .rodata : ALIGN(4K) { *(.rodata .rodata.*) } :rodata
    .data : ALIGN(4K) { *(.data .data.*) } :data
    .bss : ALIGN(4K) { *(COMMON) *(.bss .bss.*) } :data
    kernel_end = .;
    ASSERT(kernel_end < 1024M, "Kernel exceeds bootstrap identity mapping")
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
