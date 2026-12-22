// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/checked_copy.h>
#include <stdint.h>

namespace {
using Copy = size_t (*)(void*, const void*, size_t);
Copy helper;
}

extern "C" void __tunix_checked_copy_startup(uintptr_t entry) {
    helper = reinterpret_cast<Copy>(entry);
}

extern "C" size_t tunix_copy_checked(void* destination, const void* source, size_t bytes) {
    // Startup publishes this immutable pointer before application threads run.
    // Older kernels fail closed; an ordinary memcpy is not a safe fallback.
    return helper ? helper(destination, source, bytes) : bytes;
}
