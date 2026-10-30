#include <kernel/diagnostic.hpp>
#include <kernel/diagnostic_log.hpp>
#include <kernel/console.hpp>
#include <kernel/display.hpp>
#include <kernel/serial.hpp>

namespace kernel::diagnostic {
// Boot-owned storage remains readable in a stopped VM, including after panic.
// A later report worker will consume the same bounded window/read interface.
constinit BootLog transcript;
namespace {
const char* phase = "00 kernel entry";
bool failed, message_ready;
char failure[512];

void append_text(char*& target, const char* text, const char* end) {
    while (target < end && *text)
        *target++ = *text++;
}
}

void capture(const char* text) {
    transcript.append(text);
}

const char* last_phase() {
    return __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
}

const char* fatal_message() {
    return __atomic_load_n(&message_ready, __ATOMIC_ACQUIRE) ? failure : nullptr;
}

void checkpoint(const char* next) {
    __atomic_store_n(&phase, next, __ATOMIC_RELEASE);
    // This also works before CPU-local GS and ordinary record locking exist.
    console::write("[boot] ", console::Color::light_cyan);
    console::write(next);
    console::write("\n");
}

void begin() {
    console::write("diagnostic: build " TUNIX_DIAGNOSTIC_BUILD " " __DATE__ " " __TIME__ "\n");
    checkpoint("00 kernel entry");
}

void display_ready() {
    // BSP only, immediately after permanent framebuffer mapping. Replay the
    // early transcript once without recapturing it or depending on a UART.
    BootLog::Window window;
    if (!transcript.window(window))
        return;
    display::write("[boot] framebuffer mapped; early checkpoints follow\n",
                   console::Color::light_cyan);
    const auto stop = window.end;
    auto offset = window.begin;
    if (stop - offset > BootLog::max_append)
        offset = stop - BootLog::max_append;
    while (offset < stop) {
        char text[BootLog::max_read + 1];
        size_t count = 0;
        if (transcript.read(offset, text, size_t(stop - offset), count) != BootLog::Result::ok ||
            !count)
            break;
        text[count] = 0;
        display::write(text);
        offset += count;
    }
}

bool fatal(const char* component, const char* message) {
    if (__atomic_exchange_n(&failed, true, __ATOMIC_ACQ_REL))
        return true;
    auto* cursor = failure;
    const auto* end = failure + sizeof(failure) - 2;
    append_text(cursor, "\n[panic] phase=", end);
    append_text(cursor, last_phase(), end);
    append_text(cursor, "\n", end);
    append_text(cursor, component, end);
    append_text(cursor, ": ", end);
    append_text(cursor, message, end);
    *cursor++ = '\n';
    *cursor = 0;
    __atomic_store_n(&message_ready, true, __ATOMIC_RELEASE);

    // Publish retained evidence before touching either hardware sink. A busy
    // capture buffer can drop this span; the separate failure record survives.
    capture(failure);
    display::freeze_with_message(failure);
    serial::write(failure, console::Color::light_red);
    return true;
}

void fatal_exception(uint64_t vector, uint64_t error, uint64_t rip, uint64_t cr2) {
    // Include essential registers in the reserved band itself: concurrent fatal
    // writers may have interrupted the ordinary scrolling register dump.
    char message[128];
    auto* cursor = message;
    const auto* end = message + sizeof(message) - 1;
    auto field = [&](const char* name, uint64_t value) {
        append_text(cursor, name, end);
        append_text(cursor, "0x", end);
        for (unsigned i = 0; i < 16 && cursor < end; ++i)
            *cursor++ = "0123456789abcdef"[(value >> (60 - 4 * i)) & 15];
    };
    field("vector=", vector);
    field(" error=", error);
    field("\nrip=", rip);
    field(" cr2=", cr2);
    *cursor = 0;
    fatal("exception", message);
}
} // namespace kernel::diagnostic
