#pragma once
#include <tunix/terminal_cell.h>
#include <kernel/color.hpp>
#include <stdint.h>
#include <tunix/terminal_cursor.h>
#include <kernel/memory.hpp>

namespace kernel::display {
// After permanent paging, before SMP. No firmware calls or allocating writes.
bool initialize(const memory::BootInfo& boot);
unsigned width();
unsigned height();
void write(const char* text, console::Color color = console::Color::light_gray);
bool update_cells(unsigned first, const tunix_terminal_cell* cells, unsigned count, unsigned cursor,
                  unsigned shape = TU_CURSOR_UNDERLINE);
void write_terminal(const char* text);
// Diagnostic builds reserve a fatal band outside the ordinary renderer. The
// first fatal owner can paint it without locks, even over an interrupted write.
// No display output is possible before initialize() succeeds.
void freeze_with_message(const char* text);
}
