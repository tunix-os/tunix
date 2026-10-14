#include <kernel/vga.hpp>
#include <stddef.h>
#include <stdint.h>
#include <kernel/irq_state.hpp>

namespace {
constexpr size_t width = 80;
constexpr size_t height = 25;
constexpr uint16_t default_attribute = 0x0700; // light grey on black
auto* const screen = reinterpret_cast<volatile uint16_t*>(0xffffffff800b8000ull);
size_t row = 0;
size_t column = 0;
bool writing = false;

// Scrolling copies rows upward and clears the final row. The row/column
// cursor is protected by the nonblocking writer claim in write().
void newline() {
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
    for (size_t cell = 0; cell < width * height; ++cell) {
        screen[cell] = default_attribute | ' ';
    }
}

void write(const char* text, console::Color color) {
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
            newline();
        } else if (*text == '\r') {
            column = 0;
        } else {
            screen[row * width + column] = attribute | static_cast<uint8_t>(*text);
            if (++column == width) {
                newline();
            }
        }
    }
    __atomic_store_n(&writing, false, __ATOMIC_RELEASE);
}
}
