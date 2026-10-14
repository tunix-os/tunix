#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/cpu.hpp>
#include <stdarg.h>

namespace kernel::debug {
namespace {
SpinLock output_lock;

void character(char c) {
    char s[] = {c, 0};
    console::write(s);
}

void integer(uint64_t value, unsigned base) {
    char buffer[65];
    unsigned n = 0;
    do {
        buffer[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    while (n)
        character(buffer[--n]);
}
}

// Serialize ordinary log records and exclude local interrupt reentry. This
// small formatter accepts uint64_t for %u/%x, unlike a hosted printf ABI.
void log(Level level, const char* component, const char* format, ...) {
    if (unsigned(level) > TUNIX_LOG_LEVEL)
        return;
    LockedIrq guard(output_lock);
    const char* levels[] = {"error", "warn", "info", "debug", "trace"};
    console::write("[");
    console::write(levels[unsigned(level)]);
    console::write("] ");
    console::write("cpu=");
    integer(x86::current_cpu().id.value, 10);
    console::write(" ");
    console::write(component);
    console::write(": ");
    va_list args;
    va_start(args, format);
    for (; *format; ++format) {
        if (*format != '%') {
            character(*format);
            continue;
        }
        if (!*++format)
            break;
        switch (*format) {
        case 's': {
            const char* s = va_arg(args, const char*);
            console::write(s ? s : "(null)");
            break;
        }
        case 'c':
            character(char(va_arg(args, int)));
            break;
        case 'u':
            integer(va_arg(args, uint64_t), 10);
            break;
        case 'x':
            console::write("0x");
            integer(va_arg(args, uint64_t), 16);
            break;
        case 'p':
            console::write("0x");
            integer(reinterpret_cast<uintptr_t>(va_arg(args, void*)), 16);
            break;
        case '%':
            character('%');
            break;
        default:
            character('?');
            break;
        }
    }
    va_end(args);
    console::write("\n");
}

[[noreturn]] void panic(const char* component, const char* message) {
    // Emergency output deliberately bypasses locks, including a lock held by
    // an interrupted context. Other CPUs may interleave their fatal output.
    asm volatile("cli" : : : "memory");
    console::write("[panic] ");
    console::write(component);
    console::write(": ");
    console::write(message);
    console::write("\n");
    for (;;)
        asm volatile("hlt");
}
}
