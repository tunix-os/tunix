/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/*
 * Compress one or more complete 64-byte blocks. SysV arguments:
 *   rdi = eight native state words, rsi = unaligned input, rdx = block count,
 *   rcx = aligned table of 64 round constants shared with the scalar path.
 *
 * SHA256RNDS2 takes its message words implicitly from XMM0. After two
 * rounds ABEF becomes CDGH, so swapping the destination for the second
 * pair puts the state back in its original registers.
 */
.macro rounds offset, msg
    movdqa \offset(%rcx), %xmm0
    paddd \msg, %xmm0
    sha256rnds2 %xmm0, %xmm1, %xmm2
    pshufd $0x0e, %xmm0, %xmm0
    sha256rnds2 %xmm0, %xmm2, %xmm1
.endm

/* Rotate four groups of schedule words. Reuse the oldest register only
 * after its last round. PALIGNR supplies W[t-7..t-4] across two groups. */
.macro expand offset, a, b, c, d
    rounds \offset, \a
    sha256msg1 \b, \a
    movdqa \d, %xmm0
    palignr $4, \c, %xmm0
    paddd %xmm0, \a
    sha256msg2 \d, \a
.endm

.section .rodata.sha256,"a",@progbits
.balign 16
.Lbyteswap:
    .byte 3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12

.section .text.sha256,"ax",@progbits
#ifdef TUNIX_SHA256_USER
#define COMPRESS tunix_sha256_ni
#else
#define COMPRESS tunix_sha256_ni_preserve
#endif
.global COMPRESS
.hidden COMPRESS
.type COMPRESS,@function
COMPRESS:
#ifndef TUNIX_SHA256_USER
    /* Only legacy encodings are allowed here. They leave the high YMM/ZMM
     * lanes intact. Save every low half we touch, including implicit XMM0.
     * A kernel caller owns a bounded, non-preemptible interval. */
    sub $152, %rsp
    .irp n,0,1,2,3,4,5,6,7,8
        movdqa %xmm\n, 16*\n(%rsp)
    .endr
#endif
    /* [a,b,c,d] [e,f,g,h] -> [f,e,b,a] [h,g,d,c], low lane first. */
    movdqu 0(%rdi), %xmm1
    movdqu 16(%rdi), %xmm2
    pshufd $0xb1, %xmm1, %xmm1
    pshufd $0xb1, %xmm2, %xmm2
    movdqa %xmm2, %xmm0
    punpcklqdq %xmm1, %xmm0
    punpckhqdq %xmm1, %xmm2
    movdqa %xmm0, %xmm1

.balign 16
.Lblock:
    movdqa %xmm1, %xmm7
    movdqa %xmm2, %xmm8
    .irp n,3,4,5,6
        movdqu 16*(\n-3)(%rsi), %xmm\n
        pshufb .Lbyteswap(%rip), %xmm\n
    .endr

    .irp base,0,64,128
        expand \base+0,  %xmm3, %xmm4, %xmm5, %xmm6
        expand \base+16, %xmm4, %xmm5, %xmm6, %xmm3
        expand \base+32, %xmm5, %xmm6, %xmm3, %xmm4
        expand \base+48, %xmm6, %xmm3, %xmm4, %xmm5
    .endr
    rounds 192, %xmm3
    rounds 208, %xmm4
    rounds 224, %xmm5
    rounds 240, %xmm6

    paddd %xmm7, %xmm1
    paddd %xmm8, %xmm2
    add $64, %rsi
    dec %rdx
    jnz .Lblock

    movdqa %xmm1, %xmm0
    punpckhqdq %xmm2, %xmm0
    punpcklqdq %xmm2, %xmm1
    pshufd $0xb1, %xmm0, %xmm0
    pshufd $0xb1, %xmm1, %xmm1
    movdqu %xmm0, 0(%rdi)
    movdqu %xmm1, 16(%rdi)

#ifdef TUNIX_SHA256_USER
    /* The user ABI makes these volatile. Discard the working state. */
    .irp n,0,1,2,3,4,5,6,7,8
        pxor %xmm\n, %xmm\n
    .endr
#else
    /* Leave neither borrowed state on the stack nor hash data in registers. */
    pxor %xmm0, %xmm0
    .irp n,1,2,3,4,5,6,7,8
        movdqa 16*\n(%rsp), %xmm\n
        movdqa %xmm0, 16*\n(%rsp)
    .endr
    movdqa (%rsp), %xmm0
    movq $0, 0(%rsp)
    movq $0, 8(%rsp)
    add $152, %rsp
#endif
    ret
.size COMPRESS, .-COMPRESS
.section .note.GNU-stack,"",@progbits
