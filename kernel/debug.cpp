#include <kernel/debug.hpp>
#include <kernel/log.hpp>
#include <kernel/console.hpp>
#include <kernel/cpu.hpp>
#include <kernel/diagnostic.hpp>
#include <stdarg.h>

namespace kernel::debug {
namespace {
#if TUNIX_LOG_MIRROR
using console::Color;
constexpr const char* tags[] = {"[error]", "[warn]", "[info]", "[debug]", "[trace]"};
constexpr Color colors[] = {
    Color::light_red, Color::yellow, Color::light_cyan, Color::light_green, Color::dark_gray,
};
#endif
}

// One console record covers both the scoped colored tag and its ordinary body.
// Shared printf output uses the same lock, so records cannot interleave on SMP.
void log(Level level, const char* component, const char* format, ...) {
    if (unsigned(level) > TUNIX_LOG_LEVEL)
        return;

    va_list args;
    va_start(args, format);
    va_list retained;
    va_copy(retained, args);
    logging::capture(unsigned(level), component, format, retained);
    va_end(retained);
#if TUNIX_LOG_MIRROR
    console::Record record;
    console::write(tags[unsigned(level)], colors[unsigned(level)]);
    record.printf(" cpu=%u %s: ", uint64_t(x86::current_cpu().id.value), component);
    console::vprintf(format, args);
    console::write("\n");
#endif
    va_end(args);
}

[[noreturn]] void panic(const char* component, const char* message) {
    // Emergency output deliberately bypasses locks, including a lock held by
    // an interrupted context. Other CPUs may interleave their fatal output.
    asm volatile("cli" : : : "memory");
    if (diagnostic::fatal(component, message)) {
        for (;;)
            asm volatile("hlt");
    }
    console::write("[panic]", console::Color::light_red);
    console::write(" ");
    console::write(component);
    console::write(": ");
    console::write(message);
    console::write("\n");
    for (;;)
        asm volatile("hlt");
}
}
