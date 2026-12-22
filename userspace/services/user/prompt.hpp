// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <signal.h>

namespace service::users {
/** Single-threaded interactive frontend state. Secrets use ordinary terminal
 * descriptors, including direct libc dispatch, and restore echo on every exit. */
extern volatile sig_atomic_t interrupted;
bool signals();
/// Read one terminal response into capacity bytes including the NUL. Restore
/// echo and wipe partial input on failure. The caller wipes successful replies.
bool response(const char* prompt, char* output, size_t capacity, bool secret, int input = 0,
              int output_fd = 1);
}
