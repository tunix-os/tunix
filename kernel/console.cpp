#include <kernel/console.hpp>
#include <kernel/serial.hpp>
#include <kernel/vga.hpp>

namespace kernel::console {
void initialize() {
    serial::initialize();
    vga::initialize();
}

void write(const char* text) {
    vga::write(text);
    serial::write(text);
}
}
