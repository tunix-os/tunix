#include <kernel/diagnostic.hpp>
#include <kernel/diagnostic_log.hpp>
#include <kernel/display.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::diagnostic {
extern BootLog transcript;
namespace {
// Freeze a bounded copy, not the producer: later error output still reaches
// the live transcript and fatal band. Replay never feeds its text back into it.
char snapshot[BootLog::capacity];
char page[2048];

void text(char*& out, const char* value) {
    while (*value)
        *out++ = *value++;
}
void number(char*& out, uint64_t value) {
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *out++ = digits[--count];
}

// Sixteen body rows leave room for the header and explicit snapshot limits in
// the twenty-row ordinary console. Wrap before the hardware's last column so
// a following LF never creates an unintended extra row.
size_t body(size_t offset, size_t end, char*& out) {
    unsigned rows = 0, column = 0;
    while (offset < end && rows < 16) {
        char c = snapshot[offset++];
        if (c == '\r')
            continue;
        if (c == '\n') {
            *out++ = '\n';
            column = 0;
            ++rows;
        } else {
            *out++ = c == '\t' ? ' ' : c;
            if (++column == 78) {
                *out++ = '\n';
                column = 0;
                ++rows;
            }
        }
    }
    if (column)
        *out++ = '\n';
    return offset;
}
}

static void run(void*) {
    // Leave the initial userspace completion screen visible before taking a
    // single snapshot. No IRQ-disabled section, renderer lock or log claim is
    // held over either this wait or the page dwell time.
    thread::sleep_until(clock::now() + 10000000000ull);
    BootLog::Window window;
    while (!transcript.window(window))
        thread::sleep_until(clock::now() + 1000000);
    size_t length = 0;
    while (window.begin + length < window.end) {
        size_t copied = 0;
        const auto result = transcript.read(window.begin + length, snapshot + length,
                                            window.end - window.begin - length, copied);
        if (result != BootLog::Result::ok || !copied)
            break; // A partial capture is labeled explicitly, never silently retried.
        length += copied;
    }
    unsigned pages = 0;
    for (size_t offset = 0; offset < length; ++pages) {
        auto* out = page;
        offset = body(offset, length, out);
    }
    if (!pages)
        pages = 1;
    for (uint64_t cycle = 1;; ++cycle) {
        size_t offset = 0;
        for (unsigned index = 1; index <= pages; ++index) {
            if (fatal_message())
                return;
            auto* out = page;
            for (unsigned row = 0; row < 20; ++row)
                *out++ = '\n';
            text(out, "BOOT REPLAY page "); number(out, index);
            text(out, "/"); number(out, pages);
            text(out, " cycle "); number(out, cycle); text(out, "\n");
            text(out, "Snapshot start="); number(out, window.begin);
            text(out, " dropped="); number(out, window.dropped_spans);
            text(out, " limited="); number(out, window.limited_spans); text(out, "\n");
            offset = body(offset, length, out);
            text(out, length == window.end - window.begin
                          ? "[fixed snapshot; later events are not replayed]"
                          : "[PARTIAL snapshot; capture changed during copy]");
            *out = 0;
            display::write(page);
            thread::sleep_until(clock::now() + 3000000000ull);
        }
    }
}
void replay() {
    // The bootstrap continuation is an idle context and cannot sleep. Give
    // presentation its own ordinary schedulable thread.
    auto* worker = thread::create(run, nullptr);
    if (!worker)
        debug::panic("diagnostic", "cannot create replay worker");
    thread::release(*worker);
}
} // namespace kernel::diagnostic
