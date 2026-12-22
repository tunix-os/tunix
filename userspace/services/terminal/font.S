/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

.section .rodata
.globl terminal_strike, terminal_strike_end
.hidden terminal_strike, terminal_strike_end
terminal_strike:
.incbin TUNIX_FONT_STRIKE
terminal_strike_end:
.incbin "third_party/fira-code/LICENSE"
.section .note.GNU-stack,"",@progbits
