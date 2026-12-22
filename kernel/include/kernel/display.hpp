// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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

/** CPU view of one linear XRGB8888 emergency target. The provider retains
 * every frame and the frame vector until it withdraws the view. */
struct EmergencyScanout {
    const uint64_t* frames{};
    uint32_t width{}, height{}, pitch{};
};

/** Publish the two boot-console targets that can be live across a hardware
 * transition. The boot-console owner publishes before arming and withdraws
 * only after scanout retirement. */
void emergency_scanout(EmergencyScanout current, EmergencyScanout pending = {});

/** In fatal context, try to paint the published targets without waiting. */
bool paint_emergency_scanout(const char* text);

// Diagnostic builds reserve a fatal band outside the ordinary renderer. The
// first fatal owner can paint it without locks, even over an interrupted write.
// No display output is possible before initialize() succeeds.
void freeze_with_message(const char* text);
}
