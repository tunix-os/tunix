// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::debug {
enum class Level : unsigned { error, warning, info, debug, trace };
// Process/boot context only. No allocation; serialized across CPUs with IF saved.
// Formats: %s %c %u %x %p %% (integers are uint64_t, pointers are void*).
// Severity tags are colored; the body retains the normal console foreground.
void log(Level level, const char* component, const char* format, ...);
/// Record an ordinary IRQ message without accessing the console in the handler.
void log_from_interrupt(Level level, const char* component, const char* format, ...);
[[noreturn]] void panic(const char* component, const char* message);
}
#ifndef TUNIX_LOG_MIRROR
#define TUNIX_LOG_MIRROR 1
#endif
#ifndef TUNIX_LOG_LEVEL
#define TUNIX_LOG_LEVEL 2
#endif
#define KLOG(level, component, ...)                                                                \
    do {                                                                                           \
        if constexpr (unsigned(::kernel::debug::Level::level) <= TUNIX_LOG_LEVEL)                  \
            ::kernel::debug::log(::kernel::debug::Level::level, component, __VA_ARGS__);           \
    } while (0)
