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

.global __signal_restorer
__signal_restorer:
    mov $15, %eax
    syscall
    ud2

.global __clone_raw
__clone_raw:
    /* fn, top, flags, argument, ptid, tls, ctid -> raw clone arguments.
     * The child resumes on its supplied stack, without a C++ call frame. */
    test %rdi, %rdi
    jz .Lbad_clone
    test %rsi, %rsi
    jz .Lbad_clone
    sub $16, %rsi
    mov %rdi, (%rsi)
    mov %rcx, 8(%rsi)
    mov %edx, %edi
    mov %r8, %rdx
    mov 8(%rsp), %r10
    mov %r9, %r8
    mov $56, %eax
    syscall
    test %rax, %rax
    jz .Lclone_child
    ret
.Lclone_child:
    pop %rax
    pop %rdi
    call *%rax
    mov %eax, %edi
    mov $60, %eax
    syscall
    ud2
.Lbad_clone:
    mov $-22, %rax
    ret
.section .note.GNU-stack,"",@progbits
