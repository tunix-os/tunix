#include <kernel/console.hpp>
#include <kernel/serial.hpp>
#include <kernel/display.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/diagnostic.hpp>
#include <stddef.h>

namespace kernel::console {
namespace {
SpinLock output_lock;

// Bound stack usage and avoid wrapping every character in an ANSI sequence.
// Storage belongs to this call, so emergency writes cannot corrupt the buffer.
class Output {
public:
    explicit Output(Color color) : color_(normalize_color(color)) {}

    void character(char value) {
        // The sinks consume C strings; match their treatment of a NUL %c.
        if (!value)
            return;
        buffer_[used_++] = value;
        if (used_ == sizeof(buffer_) - 1)
            flush();
    }

    void text(const char* value) {
        for (; *value; ++value)
            character(*value);
    }

    void integer(uint64_t value, unsigned base) {
        char digits[64];
        unsigned count = 0;
        do {
            digits[count++] = "0123456789abcdef"[value % base];
            value /= base;
        } while (value);
        while (count)
            character(digits[--count]);
    }

    void flush() {
        if (!used_)
            return;
        buffer_[used_] = 0;
        write(buffer_, color_);
        used_ = 0;
    }

private:
    Color color_;
    char buffer_[128];
    size_t used_ = 0;
};
}

Record::Record() : state_(x86::irq_save()) {
    output_lock.lock();
}

Record::~Record() {
    output_lock.unlock();
    x86::irq_restore(state_);
}

void Record::printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

void initialize() {
    serial::initialize();
}

// Both sinks receive the same text. The display may skip contended emergency output;
// serial still provides the boot/test transcript and fatal diagnostic stream.
void write(const char* text, Color color) {
    diagnostic::capture(text);
    display::write(text, color);
    serial::write(text, color);
}

void vprintf(const char* format, va_list args, Color color) {
    Output output(color);
    for (; *format; ++format) {
        if (*format != '%') {
            output.character(*format);
            continue;
        }
        if (!*++format)
            break;
        switch (*format) {
        case 's': {
            const auto* text = va_arg(args, const char*);
            output.text(text ? text : "(null)");
            break;
        }
        case 'c':
            output.character(char(va_arg(args, int)));
            break;
        case 'u':
            output.integer(va_arg(args, uint64_t), 10);
            break;
        case 'x':
            output.text("0x");
            output.integer(va_arg(args, uint64_t), 16);
            break;
        case 'p':
            output.text("0x");
            output.integer(reinterpret_cast<uintptr_t>(va_arg(args, void*)), 16);
            break;
        case '%':
            output.character('%');
            break;
        default:
            output.character('?');
            break;
        }
    }
    output.flush();
}

void printf(const char* format, ...) {
    Record record;
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

void printf(Color color, const char* format, ...) {
    Record record;
    va_list args;
    va_start(args, format);
    vprintf(format, args, color);
    va_end(args);
}
}
