.section .text,"ax"
.global _start
_start:
    xor %ebp, %ebp
    /* The native interpreter supplies its finalizer in RDX; static entry is 0. */
    test %rdx, %rdx
    jz 1f
    mov %rdx, %rdi
    call atexit
1:
    mov (%rsp), %rdi
    lea 8(%rsp), %rsi
    lea 16(%rsp,%rdi,8), %rdx
    and $-16, %rsp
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
