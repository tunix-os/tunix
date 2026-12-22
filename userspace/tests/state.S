/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .text,"ax"
.global user_state_test
user_state_test:
    push %rbx
    push %r12
    push %r13
    push %r14
    sub $64, %rsp
    mov %rdi, %r12
    mov %esi, %r14d
    mov $0, %r13d
    mov $1, %eax
    xor %ecx, %ecx
    cpuid
    test $0x08000000, %ecx
    jz .Lsetup
    xor %ecx, %ecx
    xgetbv
    and $7, %eax
    cmp $7, %eax
    jne .Lsetup
    mov $1, %r13d
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    test $0x10000, %ebx
    jz .Lsetup
    xor %ecx, %ecx
    xgetbv
    and $0xe7, %eax
    cmp $0xe7, %eax
    jne .Lsetup
    mov $2, %r13d
.Lsetup:
    test %r13d, %r13d
    jnz .Lsetup_avx
    movq %r12, %xmm15
    punpcklqdq %xmm15, %xmm15
    jmp .Lloop_start
.Lsetup_avx:
    vmovq %r12, %xmm15
    vpbroadcastq %xmm15, %ymm15
    cmp $2, %r13d
    jne .Lloop_start
    vpbroadcastq %r12, %zmm31
    mov $0x5a5a, %eax
    kmovw %eax, %k7
.Lloop_start:
    test %r14d, %r14d
    jz .Lstart_yields
    mov $39, %eax
    syscall
    mov %rax, %rdi
    mov %r14, %rsi
    mov $62, %eax
    syscall
.Lstart_yields:
    mov $64, %ebx
.Lloop:
    mov $24, %eax
    syscall
    dec %ebx
    jnz .Lloop
    test %r13d, %r13d
    jnz .Lstore_avx
    movdqu %xmm15, (%rsp)
    mov $2, %ecx
    jmp .Lcheck_start
.Lstore_avx:
    vmovdqu %ymm15, (%rsp)
    mov $4, %ecx
.Lcheck_start:
    xor %edx, %edx
.Lcheck:
    cmp %r12, (%rsp,%rdx,8)
    jne .Lfailed
    inc %edx
    loop .Lcheck
    cmp $2, %r13d
    jne .Lpassed
    vmovdqu64 %zmm31, (%rsp)
    kmovw %k7, %eax
    cmp $0x5a5a, %eax
    jne .Lfailed
    mov $8, %ecx
    xor %edx, %edx
.Lcheck_wide:
    cmp %r12, (%rsp,%rdx,8)
    jne .Lfailed
    inc %edx
    loop .Lcheck_wide
.Lpassed:
    mov $1, %eax
    add %r13d, %eax
    jmp .Ldone
.Lfailed:
    xor %eax, %eax
.Ldone:
    test %r13d, %r13d
    jz .Lpop
    vzeroupper
.Lpop:
    add $64, %rsp
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    ret
.global user_shadow_bad_return
user_shadow_bad_return:
    xorq $8, (%rsp)
    ret
.global user_shadow_bad_store
user_shadow_bad_store:
    xor %eax, %eax
    rdsspq %rax
    movq $0, (%rax)
    ret
.global user_shadow_bad_wrss
user_shadow_bad_wrss:
    xor %eax, %eax
    rdsspq %rax
    wrssq %rax, (%rax)
    ret
# Start with a fresh thread chain. Reach a newly grown page's first slot and
# issue kill directly: libc CALLs here would grow the next leaf before WRUSS.
.global user_shadow_frontier_signal
user_shadow_frontier_signal:
    xor %r8d, %r8d
    rdsspq %r8
    and $-4096, %r8
    sub $65536, %r8
.Lshadow_descend:
    rdsspq %rax
    cmp %r8, %rax
    je .Lshadow_signal
    call .Lshadow_descend
    ret
.Lshadow_signal:
    mov %rdx, %rax
    syscall
    ret
.section .note.GNU-stack,"",@progbits
