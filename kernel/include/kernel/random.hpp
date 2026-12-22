// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>

namespace kernel::random {
/// Start bounded hardware collection before userspace. No insecure fallback.
bool initialize();
bool ready();
/// Boot thread only. If the first hardware sample was short, let the
/// collector retry before publishing a production user address space.
bool wait_initial_seed();
/// Nonblocking internal request in ordinary kernel context (never IRQ/NMI).
/// Caller handles an unseeded generator explicitly; at most 4096 resident bytes.
bool bytes(void*, size_t);
/// Shared device/getrandom path. No lock spans user memory access or a wait.
long read(vfs::Transfer&, size_t, bool nonblocking);
extern const vfs::Operations operations;
}
