#pragma once
#include <kernel/color.hpp>

namespace kernel::vga {
void initialize();
void write_terminal(const char* text); // LF advances a row; CR resets the column.
void write_fatal(const char* text);
void write(const char* text, console::Color color = console::Color::light_gray);
}
