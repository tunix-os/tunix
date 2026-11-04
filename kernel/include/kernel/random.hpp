#pragma once
#include <kernel/vfs.hpp>

namespace kernel::random {
/// Start bounded hardware collection before userspace. No insecure fallback.
bool initialize();
bool ready();
/// Nonblocking internal request in ordinary kernel context (never IRQ/NMI).
/// Caller handles an unseeded generator explicitly; at most 4096 resident bytes.
bool bytes(void*, size_t);
/// Shared device/getrandom path. No lock spans user memory access or a wait.
long read(vfs::Transfer&, size_t, bool nonblocking);
extern const vfs::Operations operations;
}
