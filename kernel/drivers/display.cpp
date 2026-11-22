#include <kernel/display.hpp>
#include <kernel/display_cells.hpp>
#include <kernel/vga.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/diagnostic.hpp>
#include "font8x8.hpp"
#include <kernel/virtual_memory.hpp>

namespace kernel::display {
namespace {
// A separate five-line fatal band remains writable even over an interrupted
// ordinary renderer. It is reserved only in the diagnostic profile.
unsigned columns = 80, rows = TUNIX_DIAGNOSTIC_BOOT ? 20 : 25;
uint16_t diagnostic_cells[80 * 20 * 2];
uint16_t* cells;
uint16_t* painted;
unsigned row, column;
unsigned previous_cursor = 2000, previous_shape = TU_CURSOR_UNDERLINE;
bool ready, graphics, writing;
bool frozen;
memory::Framebuffer fb;
volatile uint8_t* pixels;
uint32_t palette[16];

void pixel(unsigned x, unsigned y, uint32_t color) {
    auto* target = pixels + size_t(y) * fb.pitch + size_t(x) * (fb.bpp / 8);
    detail::store_pixel(target, fb.bpp / 8, color);
}

void paint_glyph(unsigned cell, uint8_t character, uint32_t foreground, unsigned shape,
                 uint32_t background = 0) {
    if (character >= 128)
        character = '?';
    if (shape == TU_CURSOR_BLOCK) {
        const auto swap = foreground;
        foreground = background;
        background = swap;
    }
    for (unsigned y = 0; y < 16; ++y) {
        const auto bits = font8x8_basic[character][y / 2];
        for (unsigned x = 0; x < 8; ++x) {
            const auto color = (bits & (1u << x)) || ((shape == TU_CURSOR_UNDERLINE && y >= 14) ||
                                                      (shape == TU_CURSOR_BAR && x < 2))
                                   ? foreground
                                   : background;
            pixel((cell % columns) * 8 + x, (cell / columns) * 16 + y, color);
        }
    }
}

void paint(unsigned cell, unsigned shape) {
    unsigned foreground = (cells[cell] >> 8) & 15, background = (cells[cell] >> 12) & 15;
    // A cursor remains visible even over a cell with identical text/background.
    if (shape != TU_CURSOR_NONE && foreground == background)
        foreground ^= 7;
    paint_glyph(cell, uint8_t(cells[cell]), palette[foreground], shape, palette[background]);
    painted[cell] = cells[cell];
}

void newline(bool carriage_return = true) {
    if (carriage_return)
        column = 0;
    if (++row < rows)
        return;
    for (unsigned i = 0; i < columns * (rows - 1); ++i)
        cells[i] = cells[i + columns];
    row = rows - 1;
    for (unsigned i = row * columns; i < rows * columns; ++i)
        cells[i] = 0x0720;
}

void render(const char* text, console::Color color, bool kernel_newlines) {
    if (!ready)
        return; // Early diagnostics still reach COM1.
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE))
            return;
    }
    if (!graphics) {
        if (kernel_newlines)
            vga::write(text, color);
        else
            vga::write_terminal(text);
        return;
    }
    x86::IrqGuard guard;
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return; // Fatal/NMI output never waits on an interrupted writer.
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
            return;
        }
    }
    const auto attribute = uint16_t(uint8_t(console::normalize_color(color))) << 8;
    for (; *text; ++text) {
        if (*text == '\n') {
            newline(kernel_newlines);
        } else if (*text == '\r') {
            column = 0;
        } else if (*text == '\b') {
            if (column)
                --column;
            else if (row) {
                --row;
                column = columns - 1;
            }
        } else if (*text == '\t') {
            const auto spaces = 8 - column % 8;
            for (unsigned i = 0; i < spaces; ++i) {
                cells[row * columns + column] = attribute | ' ';
                if (++column == columns)
                    newline();
            }
        } else if (uint8_t(*text) >= 32 && *text != 127) {
            cells[row * columns + column] = attribute | uint8_t(*text);
            if (++column == columns)
                newline();
        }
    }
    const auto cursor = row * columns + column;
    for (unsigned i = 0; i < columns * rows; ++i) {
        if (cells[i] != painted[i] || i == previous_cursor || i == cursor)
            paint(i, i == cursor ? TU_CURSOR_UNDERLINE : TU_CURSOR_NONE);
    }
    previous_cursor = cursor;
    previous_shape = TU_CURSOR_UNDERLINE;
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
}
}

unsigned width() { return columns; }
unsigned height() { return rows; }

bool initialize(const memory::BootInfo& boot) {
    fb = boot.framebuffer();
    if (!fb.bytes || fb.type == 2) {
        if (!fb.bytes && boot.efi())
            return false; // No assumed legacy VGA on an EFI machine.
        vga::initialize();
        ready = true;
        return true;
    }
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        cells = diagnostic_cells;
    } else {
        columns = fb.width / 8;
        rows = fb.height / 16;
        if (columns > UINT16_MAX || rows > UINT16_MAX)
            return false; // winsize must be able to represent the handed-off viewport.
        const size_t bytes = size_t(columns) * rows * 2 * sizeof(uint16_t);
        const auto pages = (bytes + memory::page_size - 1) / memory::page_size;
        const auto physical = memory::pages.allocate(pages);
        if (!physical)
            return false;
        cells = static_cast<uint16_t*>(memory::physical_pointer({physical}));
    }
    painted = cells + columns * rows;
    previous_cursor = columns * rows;
    graphics = true;
    pixels = reinterpret_cast<volatile uint8_t*>(memory::framebuffer_base +
                                                 (fb.address & (memory::page_size - 1)));
    for (unsigned i = 0; i < 16; ++i) {
        unsigned r = (i & 4 ? 170 : 0) + (i & 8 ? 85 : 0);
        unsigned g = (i & 2 ? 170 : 0) + (i & 8 ? 85 : 0);
        unsigned b = (i & 1 ? 170 : 0) + (i & 8 ? 85 : 0);
        if (i == 6)
            g = 85;
        palette[i] = ((r >> (8 - fb.red_bits)) << fb.red_position) |
                     ((g >> (8 - fb.green_bits)) << fb.green_position) |
                     ((b >> (8 - fb.blue_bits)) << fb.blue_position);
    }
    for (uint64_t i = 0; i < fb.bytes; ++i)
        pixels[i] = 0;
    for (unsigned i = 0; i < columns * rows; ++i)
        cells[i] = painted[i] = 0x0720;
    ready = true;
    return true;
}

void write(const char* text, console::Color color) {
    render(text, color, true);
}

bool update_cells(unsigned first, const uint16_t* source, unsigned count, unsigned cursor,
                  unsigned shape) {
    if (!ready || first > columns * rows || count > columns * rows - first || cursor > columns * rows ||
        shape > TU_CURSOR_BAR)
        return false;
    if (!graphics)
        return vga::update_cells(first, source, count, cursor, shape);
    x86::IrqGuard guard;
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return false;
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
        return false;
    }
    detail::update_cells(cells, columns * rows, previous_cursor, previous_shape, first, source, count, cursor,
                         shape, paint);
    if (cursor < columns * rows) {
        row = cursor / columns;
        column = cursor % columns;
    }
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
    return true;
}

void write_terminal(const char* text) {
    diagnostic::capture(text);
    render(text, console::Color::light_gray, false);
}

void freeze_with_message(const char* text) {
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        __atomic_store_n(&frozen, true, __ATOMIC_RELEASE);
        if (!ready)
            return;
        if (!graphics) {
            vga::write_fatal(text);
            return;
        }
        // Only the first fatal owner enters here. These pixels share neither
        // cursor state nor cells with normal output, so no writer lock or
        // interrupted-context handshake is needed.
        const unsigned first = rows * columns, end = 25 * columns;
        const auto foreground = palette[uint8_t(console::Color::light_red)];
        for (unsigned cell = first; cell < end; ++cell)
            paint_glyph(cell, ' ', foreground, TU_CURSOR_NONE);
        unsigned cell = first;
        for (; *text && cell < end; ++text) {
            if (*text == '\n')
                cell = (cell / columns + 1) * columns;
            else if (*text == '\r')
                cell -= cell % columns;
            else
                paint_glyph(cell++, uint8_t(*text), foreground, TU_CURSOR_NONE);
        }
    }
}
}
