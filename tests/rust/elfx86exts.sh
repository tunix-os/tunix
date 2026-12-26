#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin
test "$(id -u)" = 1000
test ! -e /usr/bin/cargo
elfx86exts --version
elfx86exts --help > usage
grep -F "Usage: elfx86exts" usage
test "$(man -w elfx86exts)" = /usr/share/man/man1/elfx86exts.1
mandoc -Tascii -Wwarning /usr/share/man/man1/elfx86exts.1 > manual
grep -F '/lib/libc.so.1' manual

# Use exact opcodes selected by the guest assembler. The tool must inspect
# this object as data, regardless of which extensions the guest supports.
cat > sample.s <<'ASM'
.text
    adcx %rax, %rbx
    aesenc %xmm1, %xmm2
    vpbroadcastd %xmm1, %ymm2
    pdep %rsi, %rdx, %rax
    sha256msg1 %xmm1, %xmm2
    aesenc %xmm1, %xmm2
    # An incomplete VEX prefix at end of text must not stall the decoder.
    .byte 0xc4
.section .rodata
    .byte 0x0f, 0x38, 0x00, 0xc1
ASM
as -o sample.o sample.s
elfx86exts sample.o > features
cat features
for pair in 'ADX (adcx)' 'AES (aesenc)' 'AVX2 (vpbroadcastd)' 'BMI2 (pdep)' 'SHA (sha256msg1)'; do
    test "$(grep -Fxc "$pair" features)" = 1
done
grep -Fx 'Instruction set extensions used: ADX, AES, AVX2, BMI2, SHA' features

# The upstream run-on-self check, plus a native shared library and a bad input.
elfx86exts /usr/bin/elfx86exts > self
grep -F 'Instruction set extensions used: ' self
elfx86exts /lib/libc.so.1 > libc
grep -F 'CPU Generation: ' libc
if elfx86exts sample.s > error 2>&1; then exit 1; fi
grep -F 'elfx86exts: sample.s:' error
if elfx86exts missing.o > error 2>&1; then exit 1; fi
grep -F 'elfx86exts: missing.o:' error
echo 'Rust native qualification passed'
