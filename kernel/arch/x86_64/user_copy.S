/* Immutable position-independent CPL3 helper, copied into a dedicated RX page.
 * No relocations or kernel addresses may occur inside this symbol interval. */
.section .rodata.user_copy,"a",@progbits
.balign 16
.global user_copy_start, user_copy_instruction, user_copy_recovery, user_copy_end
user_copy_start:
    endbr64
    mov %rdx, %rcx
    test %rcx, %rcx
    jz user_copy_recovery
    /* Validate both full ranges without overflowing their end addresses. */
    cmp $0x10000, %rdi
    jb user_copy_recovery
    cmp $0x10000, %rsi
    jb user_copy_recovery
    movabs $0x00007ffffffff000, %rax
    sub %rdi, %rax
    jb user_copy_recovery
    cmp %rdx, %rax
    jb user_copy_recovery
    movabs $0x00007ffffffff000, %rax
    sub %rsi, %rax
    jb user_copy_recovery
    cmp %rdx, %rax
    jb user_copy_recovery
    cld
user_copy_instruction:
    rep movsb
user_copy_recovery:
    mov %rcx, %rax
    ret
user_copy_end:
.section .note.GNU-stack,"",@progbits
