#pragma once
#include <kernel/color.hpp>

namespace kernel::vga {
void initialize();
void write(const char* text, console::Color color = console::Color::light_gray);
}
