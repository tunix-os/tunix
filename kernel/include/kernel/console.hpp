// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/color.hpp>
#include <kernel/irq_state.hpp>
#include <stdarg.h>

namespace kernel::console {
void initialize();

// Color belongs to this write, never global mutable console state. Direct writes
// bypass record locking for early boot/emergency output; concurrent text can mix.
void write(const char* text, Color color = Color::light_gray);

// Serialize a normal output record after CPU-local GS initialization. Never
// acquire this guard from IRQ/NMI/fatal paths or nest it with printf().
class Record {
public:
    Record();
    ~Record();
    Record(const Record&) = delete;
    Record& operator=(const Record&) = delete;

    // Format another span inside this record without acquiring its lock again.
    void printf(const char* format, ...);

private:
    x86::IrqState state_;
};

// Allocation-free kernel formats: %s %c %u %x %p %%. Integers are uint64_t;
// pointers are void*. %x/%p include 0x. Width/precision/length modifiers are absent.
void printf(const char* format, ...);
void printf(Color color, const char* format, ...);

// Formatter only: callers provide record serialization when needed. This also
// lets the logger format a body under the same guard as its colored prefix.
void vprintf(const char* format, va_list args, Color color = Color::light_gray);
}
