.section .text,"ax"
.code64
.global x86_switch_context
.type x86_switch_context,@function
x86_switch_context:
    /* IF clear. The complete interrupted frame, if any, remains on its stack.
     * Context = { stack, image, fs_base, inactive_user_gs_base }. */
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, (%rdi)
    mov %rdi, %r12
    mov %rsi, %r13
    sub $8, %rsp
    mov 8(%r12), %rdi
    call x86_xstate_save
    cmpl $0, x86_fsgsbase(%rip)
    je 1f
    rdfsbase %rax
    jmp 2f
1:  mov $0xc0000100, %ecx
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
2:  mov %rax, 16(%r12)
    mov $0xc0000102, %ecx       /* Kernel GS remains the CPU-local pointer. */
    rdmsr
    shl $32, %rdx
    or %rdx, %rax
    mov %rax, 24(%r12)
    mov 16(%r13), %rax
    cmpl $0, x86_fsgsbase(%rip)
    je 3f
    wrfsbase %rax
    jmp 4f
3:  mov %rax, %rdx
    shr $32, %rdx
    mov $0xc0000100, %ecx
    wrmsr
4:  mov 24(%r13), %rax
    mov %rax, %rdx
    shr $32, %rdx
    mov $0xc0000102, %ecx
    wrmsr
    mov 8(%r13), %rdi
    call x86_xstate_restore
    mov (%r13), %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size x86_switch_context, .-x86_switch_context
.section .note.GNU-stack,"",@progbits
