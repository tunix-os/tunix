// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>

namespace powerdown {
/** Request runsvdir's orderly stop and wait for its supervision group. */
void daemons(pid_t supervisor);
/** Send TERM, then close admission and kill and drain any remaining clients. */
void users();
/** Wait for an owned child to stop, escalating to KILL after its grace. */
void child(pid_t pid, bool send_term = true, unsigned grace_ms = 1500);
/** Drain remaining services and give the kernel its final storage/ACPI turn. */
[[noreturn]] void finish();
}
