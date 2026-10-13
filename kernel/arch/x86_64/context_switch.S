.section .text,"ax"
.code64
.global x86_switch_context
.type x86_switch_context,@function
x86_switch_context:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, (%rdi)
    mov %rsi, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
.size x86_switch_context, .-x86_switch_context
.section .note.GNU-stack,"",@progbits
