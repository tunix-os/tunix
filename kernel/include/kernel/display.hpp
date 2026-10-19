#pragma once
#include <kernel/color.hpp>
#include <kernel/memory.hpp>

namespace kernel::display {
// After permanent paging, before SMP. No firmware calls or allocating writes.
bool initialize(const memory::BootInfo& boot);
void write(const char* text, console::Color color = console::Color::light_gray);
void write_terminal(const char* text);
}
