#pragma once
#include <kernel/color.hpp>
#include <stdint.h>

namespace kernel::vga {
void initialize();
bool update_cells(unsigned first, const uint16_t* cells, unsigned count, unsigned cursor);
void write_terminal(const char* text); // LF advances a row; CR resets the column.
void write_fatal(const char* text);
void write(const char* text, console::Color color = console::Color::light_gray);
}
