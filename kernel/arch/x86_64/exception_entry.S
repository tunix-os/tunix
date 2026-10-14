.section .text,"ax"
.code64
.extern x86_interrupt_dispatch
.altmacro
.macro handler number
.global interrupt_\number
interrupt_\number:
    /* Normalize to [vector, error, RIP, CS, RFLAGS, RSP, SS]. Only hardware
       exceptions push error codes; never use INT on these exception vectors. */
    .if (\number != 8) && (\number != 10) && (\number != 11) && (\number != 12) && (\number != 13) && (\number != 14) && (\number != 17) && (\number != 21) && (\number != 29) && (\number != 30)
        pushq $0
    .endif
    pushq $\number
    jmp interrupt_common
.endm
.set vector, 0
.rept 256
    handler %vector
    .set vector, vector + 1
.endr

/* This push order is the InterruptFrame ABI. Save all GPRs even though
 * C++ follows SysV: interrupted code did not make an ordinary function call. */
interrupt_common:
    push %rax
    push %rcx
    push %rdx
    push %rbx
    push %rbp
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    /* Snapshot fault address before another exception can overwrite CR2.
     * The frame anchor survives temporary alignment and optional SIMD storage. */
    mov %cr2, %rax
    push %rax
    cld                         /* SysV requires DF=0; IRET restores saved DF. */
    mov %rsp, %rbp               /* Callee-saved anchor across stack alignment. */
    xor %r12d, %r12d             /* Zero means the GPR-only fast path. */

    /* The handler's opt-in metadata chooses entry cost. Ordinary IRQ code
     * never touches SIMD; opted-in handlers need a full private state image. */
    mov %gs:0, %rax
    mov x86_handler_state_offset(%rip), %edx
    add %rdx, %rax
    mov 128(%rbp), %rcx          /* normalized vector */
    cmpb $0, (%rax,%rcx)
    je .Lgeneral_handler
    mov x86_xstate_bytes(%rip), %eax
    sub %rax, %rsp
    and $-64, %rsp
    mov %rsp, %r12               /* Per-entry image, also on nested IST stacks. */
    mov %rsp, %rdi
    call x86_xstate_save_full
    lea x86_initial_xstate(%rip), %rdi
    call x86_xstate_restore      /* Clean x87/MXCSR/vector state for C++ handlers. */
    jmp .Ldispatch
.Lgeneral_handler:
    and $-16, %rsp
.Ldispatch:
    mov %rbp, %rdi
    call x86_interrupt_dispatch
    mov %rbp, %rdi

    /* Dispatch has already unwound nesting and completed hardware EOI.
     * A preempted frame remains on this thread's stack until it resumes here. */
    call x86_interrupt_return   /* IF remains clear; EOI/nesting already done. */
    test %r12, %r12
    jz .Lrestore_gprs
    mov %r12, %rdi
    call x86_xstate_restore
.Lrestore_gprs:
    mov %rbp, %rsp
    add $8, %rsp                 /* CR2 snapshot */
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rbp
    pop %rbx
    pop %rdx
    pop %rcx
    pop %rax
    add $16, %rsp                /* vector and normalized error code */
    iretq

.section .rodata,"a"
.balign 8
.global interrupt_entries
interrupt_entries:
.macro entry number
    .quad interrupt_\number
.endm
.set vector, 0
.rept 256
    entry %vector
    .set vector, vector + 1
.endr
.section .note.GNU-stack,"",@progbits
