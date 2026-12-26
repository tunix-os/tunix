/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

/* The kernel lends this page to CPL3. Include no other resident bytes,
 * including alignment fill from neighboring kernel objects. */
.section .rodata.linux_vdso,"a",@progbits
.balign 4096,0
.global linux_vdso_start
linux_vdso_start:
    .incbin TUNIX_LINUX_VDSO
    .org linux_vdso_start + 4096, 0
.section .note.GNU-stack,"",@progbits
