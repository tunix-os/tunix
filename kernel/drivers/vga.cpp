#include <kernel/vga.hpp>
#include <stddef.h>
#include <stdint.h>

namespace {
constexpr size_t width = 80;
constexpr size_t height = 25;
constexpr uint16_t attribute = 0x0700; // light grey on black
auto* const screen = reinterpret_cast<volatile uint16_t*>(0xb8000);
size_t row = 0;
size_t column = 0;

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
        screen[cell] = attribute | ' ';
    }
}
}

namespace kernel::vga {
void initialize() {
    row = column = 0;
    for (size_t cell = 0; cell < width * height; ++cell) {
        screen[cell] = attribute | ' ';
    }
}

void write(const char* text) {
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
}
}
