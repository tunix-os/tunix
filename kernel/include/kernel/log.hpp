// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdarg.h>
#include <stdint.h>

namespace kernel::logging {
bool initialize(); // After common-clock qualification and thread worker startup.
void capture(unsigned level, const char* component, const char* format, va_list,
             bool defer_console = false);
long open(unsigned flags);
}
