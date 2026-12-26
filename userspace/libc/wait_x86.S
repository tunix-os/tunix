/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* crt glibc's cet.h emits the GNU property note and matching ENDBR
 * entries when built for the Linux ABI. Internal probe resumes are
 * sigreturn targets, never indirect function calls. */
#if defined(TUNIX_LINUX_TRANSPORT)
#include <cet.h>
#else
#define _CET_ENDBR
#endif
.text
/* One bounded attempt, with the acquire recheck after arming. x86 loads provide
 * acquire ordering; the C++ caller supplies the compiler boundary. A context
 * switch may destroy monitor state, so no attempt depends on a matching store.
 * The probe recovery labels preserve the ordinary/shadow CALL/RET pair. */
.global __tunix_mwaitx, __tunix_mwaitx_begin, __tunix_mwaitx_end, __tunix_mwaitx_fault
.type __tunix_mwaitx,@function
__tunix_mwaitx:
    _CET_ENDBR
    push %rbx
    mov %edx,%ebx
    mov %rdi,%rax
    xor %ecx,%ecx
    xor %edx,%edx
__tunix_mwaitx_begin:
    monitorx
    cmp %esi,(%rdi)
    jne 1f
    mov $0xf0,%eax             /* AMD shallow C0 request. */
    mov $2,%ecx                /* Timer enabled, interrupt-break extension unused. */
    mwaitx                    /* EBX is strictly nonzero and <= 4096. */
__tunix_mwaitx_end:
1:  mov $1,%eax
    pop %rbx
    ret
__tunix_mwaitx_fault:
    xor %eax,%eax
    pop %rbx
    ret
.size __tunix_mwaitx,.-__tunix_mwaitx

.global __tunix_umwait, __tunix_umwait_begin, __tunix_umwait_end, __tunix_umwait_fault
.type __tunix_umwait,@function
__tunix_umwait:
    _CET_ENDBR
    mov %edx,%r8d
__tunix_umwait_begin:
    umonitor %rdi
    cmp %esi,(%rdi)
    jne 2f
    lfence
    rdtsc
    shl $32,%rdx
    or %rdx,%rax
    add %r8,%rax
    mov %rax,%rdx
    shr $32,%rdx
    xor %ecx,%ecx              /* Shallow C0.1; kernel also disables C0.2. */
    umwait %ecx
__tunix_umwait_end:
2:  mov $1,%eax
    ret
__tunix_umwait_fault:
    xor %eax,%eax
    ret
.size __tunix_umwait,.-__tunix_umwait
/* Fault recovery is exercised even on machines without optional waits. */
.section .text.wait_probe,"ax",@progbits
.global __tunix_wait_probe_failure, __tunix_wait_probe_end, __tunix_wait_probe_return
.type __tunix_wait_probe_failure,@function
__tunix_wait_probe_failure:
    _CET_ENDBR
    ud2
__tunix_wait_probe_end:
    mov $1,%eax
    ret
__tunix_wait_probe_return:
    xor %eax,%eax
    ret
.size __tunix_wait_probe_failure,.-__tunix_wait_probe_failure
.section .note.GNU-stack,"",@progbits
