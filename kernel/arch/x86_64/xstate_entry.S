.section .text,"ax"
.code64
/* All helpers use only caller-saved GPRs. Images use the 64-bit standard layout.
 * Transient interrupt images always use full XSAVE, never modified-state skip. */
.global x86_xstate_save_full
x86_xstate_save_full:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxsave
    movq $0, 512(%rdi)
    movq $0, 520(%rdi)
    movq $0, 528(%rdi)
    movq $0, 536(%rdi)
    movq $0, 544(%rdi)
    movq $0, 552(%rdi)
    movq $0, 560(%rdi)
    movq $0, 568(%rdi)
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    xsave64 (%rdi)
    ret
.global x86_xstate_save
x86_xstate_save:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxsave
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    cmpl $2, x86_xstate_mode(%rip)
    jne .Lxsave
    xsaveopt64 (%rdi)
    ret
.Lxsave:
    xsave64 (%rdi)
    ret
.Lfxsave:
    fxsave64 (%rdi)
    ret
.global x86_xstate_restore
x86_xstate_restore:
    cmpl $0, x86_xstate_mode(%rip)
    je .Lfxrestore
    mov x86_xstate_mask(%rip), %eax
    mov x86_xstate_mask+4(%rip), %edx
    xrstor64 (%rdi)
    ret
.Lfxrestore:
    fxrstor64 (%rdi)
    ret
.section .note.GNU-stack,"",@progbits
