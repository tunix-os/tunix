// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/color.hpp>

namespace kernel::serial {
void initialize();
void write_raw(const char* text); // Terminal layer already applied output processing.
void write(const char* text, console::Color color = console::Color::light_gray);
}
