#include <kernel/display.hpp>
#include <kernel/vga.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/diagnostic.hpp>
#include "font8x8.hpp"

namespace kernel::display {
namespace {
// A separate five-line fatal band remains writable even over an interrupted
// ordinary renderer. It is reserved only in the diagnostic profile.
constexpr unsigned columns = 80, rows = TUNIX_DIAGNOSTIC_BOOT ? 20 : 25;
uint16_t cells[columns * rows], painted[columns * rows];
unsigned row, column;
unsigned previous_cursor;
bool ready, graphics, writing;
bool frozen;
memory::Framebuffer fb;
volatile uint8_t* pixels;
uint32_t palette[16];

void pixel(unsigned x, unsigned y, uint32_t color) {
    auto* target = pixels + size_t(y) * fb.pitch + size_t(x) * (fb.bpp / 8);
    // Byte stores support unaligned 24-bit modes and arbitrary padded pitches.
    for (unsigned byte = 0; byte < fb.bpp / 8; ++byte)
        target[byte] = uint8_t(color >> (byte * 8));
}

void paint_glyph(unsigned cell, uint8_t character, uint32_t foreground, bool cursor,
                 uint32_t background = 0) {
    if (character >= 128)
        character = '?';
    for (unsigned y = 0; y < 16; ++y) {
        const auto bits = font8x8_basic[character][y / 2];
        for (unsigned x = 0; x < 8; ++x) {
            const auto color = (bits & (1u << x)) || (cursor && y >= 14) ? foreground : background;
            pixel((cell % columns) * 8 + x, (cell / columns) * 16 + y, color);
        }
    }
}

void paint(unsigned cell, bool cursor) {
    paint_glyph(cell, uint8_t(cells[cell]), palette[(cells[cell] >> 8) & 15], cursor,
                palette[(cells[cell] >> 12) & 15]);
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
            paint(i, i == cursor);
    }
    previous_cursor = cursor;
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
}
}

bool initialize(const memory::BootInfo& boot) {
    fb = boot.framebuffer();
    if (!fb.bytes || fb.type == 2) {
        if (!fb.bytes && boot.efi())
            return false; // No assumed legacy VGA on an EFI machine.
        vga::initialize();
        ready = true;
        return true;
    }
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

bool update_cells(unsigned first, const uint16_t* source, unsigned count, unsigned cursor) {
    if (!ready || first > columns * rows || count > columns * rows - first || cursor > 2000)
        return false;
    if (!graphics)
        return vga::update_cells(first, source, count, cursor);
    x86::IrqGuard guard;
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return false;
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
        return false;
    }
    if (previous_cursor < columns * rows)
        paint(previous_cursor, false);
    for (unsigned i = 0; i < count; ++i) {
        // Redraw only changed glyphs; a userspace row update often changes just
        // a counter or a few typed characters, not all eighty cells.
        if (cells[first + i] != source[i]) {
            cells[first + i] = source[i];
            paint(first + i, false);
        }
    }
    if (cursor < columns * rows) {
        row = cursor / columns;
        column = cursor % columns;
        paint(cursor, true);
    }
    previous_cursor = cursor;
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
        constexpr unsigned first = rows * columns, end = 25 * columns;
        const auto foreground = palette[uint8_t(console::Color::light_red)];
        for (unsigned cell = first; cell < end; ++cell)
            paint_glyph(cell, ' ', foreground, false);
        unsigned cell = first;
        for (; *text && cell < end; ++text) {
            if (*text == '\n')
                cell = (cell / columns + 1) * columns;
            else if (*text == '\r')
                cell -= cell % columns;
            else
                paint_glyph(cell++, uint8_t(*text), foreground, false);
        }
    }
}
}
