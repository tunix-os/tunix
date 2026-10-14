#include <kernel/console.hpp>
#include <kernel/serial.hpp>
#include <kernel/vga.hpp>

namespace kernel::console {
void initialize() {
    serial::initialize();
    vga::initialize();
}

// Both sinks receive the same text. VGA may skip contended emergency output;
// serial still provides the boot/test transcript and fatal diagnostic stream.
void write(const char* text) {
    vga::write(text);
    serial::write(text);
}
}
