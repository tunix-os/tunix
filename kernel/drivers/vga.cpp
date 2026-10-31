#include <kernel/vga.hpp>
#include <stddef.h>
#include <stdint.h>
#include <kernel/irq_state.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/diagnostic.hpp>

namespace {
constexpr size_t width = 80;
constexpr size_t height = TUNIX_DIAGNOSTIC_BOOT ? 20 : 25;
constexpr uint16_t default_attribute = 0x0700; // light grey on black
auto* const screen = reinterpret_cast<volatile uint16_t*>(0xffffffff800b8000ull);
size_t row = 0;
size_t column = 0;
bool writing = false;

// Scrolling copies rows upward and clears the final row. The row/column
// cursor is protected by the nonblocking writer claim in write().
void newline(bool carriage_return = true) {
    if (carriage_return)
        column = 0;
    if (++row < height) {
        return;
    }
    for (size_t cell = 0; cell < (height - 1) * width; ++cell) {
        screen[cell] = screen[cell + width];
    }
    row = height - 1;
    for (size_t cell = row * width; cell < height * width; ++cell) {
        screen[cell] = default_attribute | ' ';
    }
}
}

namespace kernel::vga {
void initialize() {
    row = column = 0;
    // Clear the diagnostic fatal band too, although normal scrolling excludes it.
    for (size_t cell = 0; cell < width * 25; ++cell) {
        screen[cell] = default_attribute | ' ';
    }
}

void render(const char* text, console::Color color, bool kernel_newlines) {
    kernel::x86::IrqGuard guard;
    // Fatal/NMI output can interrupt a logger or race another CPU. Never wait
    // on that writer; console::write still sends the message to serial.
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return;

    // The attribute is private to this write. Interrupts or another CPU never
    // change a global current color, and scrolling preserves existing cells.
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
                column = width - 1;
            }
        } else if (*text == '\t') {
            const auto spaces = 8 - column % 8;
            for (size_t i = 0; i < spaces; ++i) {
                screen[row * width + column] = attribute | ' ';
                if (++column == width)
                    newline();
            }
        } else if (static_cast<uint8_t>(*text) >= 32 && *text != 127) {
            screen[row * width + column] = attribute | static_cast<uint8_t>(*text);
            if (++column == width) {
                newline();
            }
        }
    }
    const auto cursor = uint16_t(row * width + column);
    x86::out8(0x3d4, 0x0f);
    x86::out8(0x3d5, uint8_t(cursor));
    x86::out8(0x3d4, 0x0e);
    x86::out8(0x3d5, uint8_t(cursor >> 8));
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
}

bool update_cells(unsigned first, const uint16_t* cells, unsigned count, unsigned cursor) {
    if (first > width * height || count > width * height - first || cursor > 2000)
        return false;
    x86::IrqGuard guard;
    if (__atomic_exchange_n(&writing, true, __ATOMIC_ACQUIRE))
        return false;
    for (unsigned i = 0; i < count; ++i)
        screen[first + i] = cells[i];
    x86::out8(0x3d4, 0x0a);
    x86::out8(0x3d5, cursor == 2000 ? 0x20 : 14);
    if (cursor < width * height) {
        row = cursor / width;
        column = cursor % width;
        x86::out8(0x3d4, 0x0f);
        x86::out8(0x3d5, uint8_t(cursor));
        x86::out8(0x3d4, 0x0e);
        x86::out8(0x3d5, uint8_t(cursor >> 8));
    }
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
    return true;
}

void write(const char* text, console::Color color) {
    render(text, color, true);
}

void write_terminal(const char* text) {
    render(text, console::Color::light_gray, false);
}

void write_fatal(const char* text) {
    if constexpr (TUNIX_DIAGNOSTIC_BOOT) {
        constexpr size_t first = height * width, end = 25 * width;
        for (size_t cell = first; cell < end; ++cell)
            screen[cell] = 0x0c20;
        size_t cell = first;
        for (; *text && cell < end; ++text) {
            if (*text == '\n')
                cell = (cell / width + 1) * width;
            else if (*text == '\r')
                cell -= cell % width;
            else
                screen[cell++] = 0x0c00 | uint8_t(*text);
        }
    }
}
}
