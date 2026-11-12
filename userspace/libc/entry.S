.section .text,"ax"
.global _start
_start:
    xor %ebp, %ebp
    mov %rsp, %r12
    mov %rdx, %r13
    mov %rcx, %r14
    mov %rsp, %rdi
    and $-16, %rsp
    call __tunix_early_start
    mov %r12, %rdi
    call __tunix_thread_startup
    test %r13, %r13
    jz 1f
    mov %r13, %rdi
    call atexit
    call *%r14
1:
    mov (%r12), %rdi
    lea 8(%r12), %rsi
    lea 16(%r12,%rdi,8), %rdx
    call main
    mov %eax, %edi
    call exit
    ud2

.section .note.GNU-stack,"",@progbits
