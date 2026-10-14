#include <kernel/serial.hpp>
#include <stdint.h>

namespace {
constexpr uint16_t com1 = 0x3f8;

void out(uint16_t port, uint8_t value) {
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

uint8_t in(uint16_t port) {
    uint8_t value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

// COM1 is polled so output works before IRQ routing or deferred workers
// exist. Wait for transmit-buffer availability before writing the next byte.
void put(char c) {
    while ((in(com1 + 5) & 0x20) == 0) {
        asm volatile("pause");
    }
    out(com1, static_cast<uint8_t>(c));
}
}

namespace kernel::serial {
void initialize() {
    out(com1 + 1, 0);    // interrupts disabled
    out(com1 + 3, 0x80); // divisor latch
    out(com1, 1);        // 115200 baud
    out(com1 + 1, 0);
    out(com1 + 3, 0x03); // 8 data bits, no parity, 1 stop bit
    out(com1 + 2, 0xc7); // FIFO enabled and cleared
    out(com1 + 4, 0x03); // DTR and RTS
}

// Translate kernel newlines to the CR/LF pair expected by serial terminals.
// The VGA sink independently interprets the original text controls.
void write(const char* text) {
    for (; *text; ++text) {
        if (*text == '\n') {
            put('\r');
        }
        put(*text);
    }
}
}
