// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/diagnostic.hpp>
#include <kernel/display.hpp>
#include <kernel/serial.hpp>
#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
#include <kernel/console.hpp>
#include <kernel/diagnostic_log.hpp>
#include <kernel/format.hpp>
#include <kernel/heap.hpp>
#include <kernel/log_ring.hpp>
#include <kernel/memory.hpp>
#endif

namespace kernel::diagnostic {
namespace {
bool failed;
char failure[512];

void append_text(char*& target, const char* text, const char* end) {
    while (target < end && *text)
        *target++ = *text++;
}
}

#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
// Boot-owned storage remains available for a post-mortem in a stopped VM.
constinit BootLog transcript;

namespace {
const char* phase = "00 kernel entry";
bool message_ready;
}

void capture(const char* text) {
    transcript.append(text);
}

void prepare_transcript(size_t processors) {
    constexpr size_t minimum = TUNIX_HARDWARE_SURVEY ? 512 * 1024 : BootLog::early_capacity;
    constexpr size_t per_cpu = 4096;
    constexpr size_t maximum = size_t(1) << 31;
    const size_t growth =
        processors <= (maximum - minimum) / per_cpu ? processors * per_cpu : maximum - minimum;
    uint64_t requested = 0;
    memory::ByteView setting;
    if (!memory::boot_information().argument("diagnostic_log_buf_len", setting) ||
        (setting.data && !logging::parse_buffer_size(setting.data, setting.size, requested)))
        console::write("[boot] ignoring malformed diagnostic_log_buf_len\n");
    size_t bytes = minimum;
    while (bytes < minimum + growth)
        bytes *= 2;
    const auto fallback = bytes;
    if (requested > bytes)
        bytes = requested;
    auto* backing = static_cast<char*>(memory::allocate(bytes));
    if (!backing && bytes != fallback) {
        bytes = fallback;
        backing = static_cast<char*>(memory::allocate(bytes));
    }
    if (!backing || !transcript.grow(backing, bytes)) {
        memory::deallocate(backing);
        console::write("[boot] diagnostic transcript using bootstrap storage\n");
        return;
    }
    console::printf("[boot] diagnostic transcript capacity-bytes=%u\n", uint64_t(bytes));
}

#if TUNIX_HARDWARE_SURVEY
namespace {
char cold_state[192];
bool cold_state_ready;
}

void handoff_summary(const char* fmt, ...) {
    if (__atomic_load_n(&cold_state_ready, __ATOMIC_ACQUIRE))
        return;
    size_t used = 0;
    va_list args;
    va_start(args, fmt);
    format::write(fmt, args, [&](char c) {
        if (used + 1 >= sizeof(cold_state))
            return false;
        cold_state[used++] = c;
        return true;
    });
    va_end(args);
    cold_state[used] = 0;
    __atomic_store_n(&cold_state_ready, true, __ATOMIC_RELEASE);
}

void seal() {
    if (__atomic_load_n(&cold_state_ready, __ATOMIC_ACQUIRE))
        console::printf("[handoff] %s\n", cold_state);
    BootLog::Window window;
    if (transcript.window(window))
        console::printf("[boot] transcript first-byte=%u dropped-spans=%u limited-spans=%u\n",
                        window.begin, window.dropped_spans, window.limited_spans);
    transcript.seal();
}
#endif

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
#endif

bool fatal(const char* component, const char* message) {
    if (__atomic_exchange_n(&failed, true, __ATOMIC_ACQ_REL))
        return true;
    auto* cursor = failure;
    const auto* end = failure + sizeof(failure) - 2;
#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
    append_text(cursor, "\n[panic] phase=", end);
    append_text(cursor, last_phase(), end);
    append_text(cursor, "\n", end);
#else
    append_text(cursor, "[panic] ", end);
#endif
    append_text(cursor, component, end);
    append_text(cursor, ": ", end);
    append_text(cursor, message, end);
#if TUNIX_HARDWARE_SURVEY
    if (__atomic_load_n(&cold_state_ready, __ATOMIC_ACQUIRE)) {
        append_text(cursor, "\n", end);
        append_text(cursor, cold_state, end);
    }
#endif
    *cursor++ = '\n';
    *cursor = 0;
    // Publish retained evidence before touching either hardware sink. A busy
    // capture buffer can drop this span; the separate failure record survives.
#if TUNIX_DIAGNOSTIC_BOOT || TUNIX_HARDWARE_SURVEY
    __atomic_store_n(&message_ready, true, __ATOMIC_RELEASE);
    capture(failure);
    display::freeze_with_message(failure);
#else
    if (!display::paint_emergency_scanout(failure))
        return false;
    display::freeze_with_message(failure);
#endif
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
