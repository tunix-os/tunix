// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/display.hpp>
#include <tunix/terminal_service.h>
#include <kernel/display_cells.hpp>
#include <kernel/vga.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/apic.hpp>
#include <kernel/spinlock.hpp>
#include <tunix/font8x8.h>
#include <kernel/virtual_memory.hpp>

namespace kernel::display {
namespace {
// A separate five-line fatal band remains writable even over an interrupted
// ordinary renderer. It is reserved only in the diagnostic profile.
unsigned columns = 80, rows = (TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY) ? 20 : 25;
tunix_terminal_cell diagnostic_cells[80 * 20 * 2];
tunix_terminal_cell* cells;
tunix_terminal_cell* painted;
unsigned row, column;
unsigned previous_cursor = 2000, previous_shape = TU_CURSOR_UNDERLINE;
bool ready, graphics, writing;
bool frozen;
memory::Framebuffer fb;
volatile uint8_t* pixels;
uint32_t palette[16];

struct EmergencyTargets {
    EmergencyScanout current, pending;
};

EmergencyTargets emergency[2];
SpinLock emergency_writers;
unsigned emergency_state;
constexpr unsigned emergency_index = 1, emergency_reader = 2;

void pixel(unsigned x, unsigned y, uint32_t color) {
    auto* target = pixels + size_t(y) * fb.pitch + size_t(x) * (fb.bpp / 8);
    detail::store_pixel(target, fb.bpp / 8, color);
}

const uint8_t* glyph(uint32_t scalar) {
    if (scalar < 128)
        return font8x8_basic[scalar];
    if (scalar >= 0xa0 && scalar <= 0xff)
        return font8x8_ext_latin[scalar - 0xa0];
    if (scalar >= 0x2500 && scalar <= 0x257f)
        return font8x8_box[scalar - 0x2500];
    if (scalar >= 0x2580 && scalar <= 0x259f)
        return font8x8_block[scalar - 0x2580];
    return font8x8_basic['?'];
}

// The BIOS VGA font uses CP437 slots. Translate before updating its shadow cells.
uint8_t vga_character(uint32_t scalar) {
    if (scalar < 128)
        return uint8_t(scalar);
    static constexpr uint16_t extended[] = {
        0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8,
        0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2,
        0x00fb, 0x00f9, 0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1,
        0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd,
        0x00bc, 0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562,
        0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534,
        0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560,
        0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
        0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df, 0x0393,
        0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6,
        0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248, 0x00b0,
        0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
    };
    for (unsigned i = 0; i < sizeof(extended) / sizeof(*extended); ++i)
        if (extended[i] == scalar)
            return uint8_t(0x80 + i);
    return '?';
}

void paint_glyph(unsigned cell, uint32_t character, uint32_t foreground, unsigned shape,
                 uint32_t background = 0) {
    const auto* bitmap = glyph(character);
    if (shape == TU_CURSOR_BLOCK) {
        const auto swap = foreground;
        foreground = background;
        background = swap;
    }
    for (unsigned y = 0; y < 16; ++y) {
        const auto bits = bitmap[y / 2];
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
    const auto attribute = tunix_terminal_cell_attribute(cells[cell]);
    unsigned foreground = attribute & 15, background = attribute >> 4;
    // A cursor remains visible even over a cell with identical text/background.
    if (shape != TU_CURSOR_NONE && foreground == background)
        foreground ^= 7;
    paint_glyph(cell, tunix_terminal_cell_scalar(cells[cell]), palette[foreground], shape,
                palette[background]);
    painted[cell] = cells[cell];
}

void newline(bool carriage_return = true, bool boot_output = false) {
    if (carriage_return)
        column = 0;
    if (++row < rows)
        return;
    // Amortize GOP repaints during verbose surveys. Keep the last three
    // quarters of the screen visible; terminal streams still scroll one row.
    const unsigned shift = TUNIX_HARDWARE_SURVEY && boot_output ? rows / 4 : 1;
    row = rows - shift;
    for (unsigned i = 0; i < columns * row; ++i)
        cells[i] = cells[i + columns * shift];
    for (unsigned i = row * columns; i < rows * columns; ++i)
        cells[i] = tunix_make_terminal_cell(' ', 7);
}

void render(const char* text, console::Color color, bool kernel_newlines) {
    if (!ready)
        return; // Early diagnostics still reach COM1.
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE))
        return;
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
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
        return;
    }
    const auto attribute = uint8_t(console::normalize_color(color));
    for (; *text; ++text) {
        if (*text == '\n') {
            newline(kernel_newlines, kernel_newlines);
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
                cells[row * columns + column] = tunix_make_terminal_cell(' ', attribute);
                if (++column == columns)
                    newline(true, kernel_newlines);
            }
        } else if (uint8_t(*text) >= 32 && *text != 127) {
            cells[row * columns + column] =
                tunix_make_terminal_cell(uint8_t(*text) < 128 ? uint8_t(*text) : '?', attribute);
            if (++column == columns)
                newline(true, kernel_newlines);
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

unsigned width() {
    return columns;
}

unsigned height() {
    return rows;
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
    if constexpr (TUNIX_DIAGNOSTIC_BOOT && !TUNIX_HARDWARE_SURVEY) {
        cells = diagnostic_cells;
    } else {
        columns = fb.width / 8;
        rows = fb.height / 16;
        if constexpr (TUNIX_HARDWARE_SURVEY)
            rows -= 5; // GOP validation guarantees at least 25 rows; reserve the fatal band.
        if (columns > UINT16_MAX || rows > UINT16_MAX)
            return false; // winsize must be able to represent the handed-off viewport.
        const size_t bytes = size_t(columns) * rows * 2 * sizeof(tunix_terminal_cell);
        const auto pages = (bytes + memory::page_size - 1) / memory::page_size;
        const auto physical = memory::pages.allocate(pages);
        if (!physical)
            return false;
        cells = static_cast<tunix_terminal_cell*>(memory::physical_pointer({physical}));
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
        cells[i] = painted[i] = tunix_make_terminal_cell(' ', 7);
    ready = true;
    return true;
}

void write(const char* text, console::Color color) {
    render(text, color, true);
}

bool update_cells(unsigned first, const tunix_terminal_cell* source, unsigned count,
                  unsigned cursor, unsigned shape) {
    if (!ready || first > columns * rows || count > columns * rows - first ||
        cursor > columns * rows || shape > TU_CURSOR_BAR)
        return false;
    if (!graphics) {
        uint16_t vga_cells[TU_TERMINAL_TRANSFER / sizeof(tunix_terminal_cell)];
        if (count > sizeof(vga_cells) / sizeof(*vga_cells))
            return false;
        for (unsigned i = 0; i < count; ++i)
            vga_cells[i] = uint16_t(tunix_terminal_cell_attribute(source[i])) << 8 |
                           vga_character(tunix_terminal_cell_scalar(source[i]));
        return vga::update_cells(first, vga_cells, count, cursor, shape);
    }
    x86::IrqGuard guard;
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return false;
    if (__atomic_load_n(&frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
        return false;
    }
    detail::update_cells(cells, columns * rows, previous_cursor, previous_shape, first, source,
                         count, cursor, shape, paint);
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

void emergency_scanout(EmergencyScanout current, EmergencyScanout pending) {
    LockedIrq writer(emergency_writers);
    auto state = __atomic_load_n(&emergency_state, __ATOMIC_ACQUIRE);
    const auto next = (state & emergency_index) ^ emergency_index;
    emergency[next] = {current, pending};
    // A fatal reader pins the published slot and its frame lists. A writer
    // racing the reader cannot withdraw the views until painting finishes.
    while (!__atomic_compare_exchange_n(&emergency_state, &state, next, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
        while (state & emergency_reader) {
            asm volatile("pause");
            state = __atomic_load_n(&emergency_state, __ATOMIC_ACQUIRE);
        }
    }
}

static void paint_emergency(const EmergencyScanout& view, const char* text) {
    constexpr auto page = memory::page_size;
    const auto columns = view.width / 8;
    const auto rows = view.height / 16;
    if (!view.frames || !columns || !rows)
        return;
    const auto count = rows < 5 ? rows : 5;
    // Iterate by scanline so each page is translated once per row segment.
    // Paint behind the ordinary cursor and always clear unused banner cells.
    for (unsigned line = 0; line < count; ++line) {
        const auto* first = text;
        while (*text && *text != '\n' && unsigned(text - first) < columns)
            ++text;
        const auto length = unsigned(text - first);
        if (*text == '\n')
            ++text;
        for (unsigned y = 0; y < 16; ++y) {
            auto offset = (uint64_t(rows - count + line) * 16 + y) * view.pitch;
            auto* pixels =
                static_cast<uint32_t*>(memory::physical_pointer({view.frames[offset / page]}));
            uint32_t* start = pixels + offset % page / 4;
            for (unsigned x = 0; x < columns * 8; ++x) {
                if (x && !(offset % page)) {
                    pixels = static_cast<uint32_t*>(
                        memory::physical_pointer({view.frames[offset / page]}));
                    start = pixels;
                }
                const auto column = x / 8;
                const auto ch = column < length ? uint8_t(first[column]) : ' ';
                const auto bits = font8x8_basic[ch < 128 ? ch : '?'][y / 2];
                pixels[offset % page / 4] = (bits & (1u << (x % 8))) ? 0x00ff6969 : 0x001c0808;
                auto* const last = pixels + offset % page / 4;
                offset += 4;
                if (!(offset % page) || x + 1 == columns * 8) {
                    // CLFLUSH works on every admitted CPU. CPUID supplies its
                    // line size. A final fence covers both candidate targets.
                    const auto reported = x86::current_cpu().capabilities.clflush_line_bytes;
                    const auto step = reported >= 4 && page % reported == 0 ? reported / 4 : 1u;
                    for (size_t pos = 0; pos <= size_t(last - start); pos += step)
                        asm volatile("clflush (%0)" ::"r"(start + pos) : "memory");
                    asm volatile("clflush (%0)" ::"r"(last) : "memory");
                }
            }
        }
    }
}

bool paint_emergency_scanout(const char* text) {
    // An NMI may interrupt the publisher. The selected slot contains either
    // the last complete publication or the new one, never a partial view.
    const auto state = __atomic_fetch_or(&emergency_state, emergency_reader, __ATOMIC_ACQUIRE);
    if (state & emergency_reader)
        return false;
    const auto& targets = emergency[state & emergency_index];
    const bool active = targets.current.frames || targets.pending.frames;
    if (active) {
        // A live provider implies initialized APICs. Stop other CPUs so
        // userspace cannot overwrite the fatal banner or arm another flip.
        (void)apic::send({0}, (3u << 18) | (4u << 8));
        paint_emergency(targets.current, text);
        paint_emergency(targets.pending, text);
        asm volatile("mfence" ::: "memory");
    }
    __atomic_fetch_and(&emergency_state, ~emergency_reader, __ATOMIC_RELEASE);
    return active;
}

void freeze_with_message(const char* text) {
    __atomic_store_n(&frozen, true, __ATOMIC_RELEASE);
    if (!ready)
        return;
    if (!graphics) {
        vga::write_fatal(text);
        return;
    }
    // Only the first fatal owner enters here. Its pixel writes bypass the
    // cursor and cell state. Diagnostic profiles reserve this band at boot.
    constexpr bool reserved = TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY;
    const unsigned first = (reserved ? rows : rows - 5) * columns;
    const unsigned end = first + 5 * columns;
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
            paint_glyph(cell++, uint8_t(*text) < 128 ? uint8_t(*text) : '?', foreground,
                        TU_CURSOR_NONE);
    }
}
}
