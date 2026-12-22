// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/log.hpp>
#include <kernel/format.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/cpu.hpp>
#include <kernel/preempt.hpp>
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
#include <thread>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <unistd.h>

namespace {
using kernel::console::Color;

struct Span {
    std::string text;
    Color color;
};

std::vector<Span> vga_spans, serial_spans;
thread_local unsigned pins;

void reset() {
    vga_spans.clear();
    serial_spans.clear();
}

std::string transcript() {
    assert(vga_spans.size() == serial_spans.size());
    std::string result;
    for (size_t i = 0; i < vga_spans.size(); ++i) {
        assert(vga_spans[i].text == serial_spans[i].text);
        assert(vga_spans[i].color == serial_spans[i].color);
        result += vga_spans[i].text;
    }
    return result;
}
}

// Use the production formatter and record lock with hosted sinks. IRQ/CPU
// pinning has no privileged side effects, but still checks balanced exclusions.
namespace kernel::x86 {
IrqState irq_save() {
    return {0};
}

void irq_restore(IrqState) {}
}

namespace kernel::preempt {
void disable() {
    ++pins;
}

void enable() {
    assert(pins);
    --pins;
}
}

namespace kernel::diagnostic {
// The hosted console has no emergency framebuffer or sealed boot transcript.
bool fatal(const char*, const char*) {
    return false;
}
}

namespace kernel::display {
void initialize() {}

void write(const char* text, Color color) {
    vga_spans.push_back({text, color});
}
}

namespace kernel::serial {
void initialize() {}

void write(const char* text, Color color) {
    serial_spans.push_back({text, color});
}
}

namespace kernel::logging {
bool deferred;

void capture(unsigned, const char*, const char* format, va_list args, bool defer_console) {
    deferred = defer_console;
    // Consume the copied va_list: console output must still see the full body.
    kernel::format::write(format, args, [](char) { return true; });
}
}

int main() {
    using kernel::console::printf;

    printf("%s %c %u %x %p %% %q tail%", "value", '!', UINT64_MAX, uint64_t(0xabcdef),
           reinterpret_cast<void*>(0x1234));
    assert(transcript() == "value ! 18446744073709551615 0xabcdef 0x1234 % ? tail");
    assert(pins == 0);

    // Exercise multiple buffer flushes and a trailing partial chunk. Color and
    // every byte must survive those boundaries in both output sinks.
    reset();
    const std::string long_text(450, 'x');
    printf(Color::light_cyan, "%s=%u", long_text.c_str(), uint64_t(123));
    assert(transcript() == long_text + "=123" && vga_spans.size() > 1);
    for (const auto& span : vga_spans)
        assert(span.color == Color::light_cyan);
    printf("plain");
    assert(vga_spans.back().color == Color::light_gray);

    reset();
    printf(Color(255), "%s:%cend", static_cast<const char*>(nullptr), 0);
    assert(transcript() == "(null):end" && vga_spans[0].color == Color::light_gray);

    // The real logger reads GS:0. Supply only this test thread's CPU-local
    // pointer, then restore the host GS base before leaving the scope.
    {
        kernel::x86::CpuLocal cpu;
        cpu.self = &cpu;
        cpu.id = {7};
        unsigned long original_gs;
        assert(syscall(SYS_arch_prctl, ARCH_GET_GS, &original_gs) == 0);
        assert(syscall(SYS_arch_prctl, ARCH_SET_GS, &cpu) == 0);
        const Color expected[] = {Color::light_red, Color::yellow, Color::light_cyan,
                                  Color::light_green, Color::dark_gray};
        const char* tags[] = {"[error]", "[warn]", "[info]", "[debug]", "[trace]"};
        for (unsigned level = 0; level < 5; ++level) {
            reset();
            kernel::debug::log(kernel::debug::Level(level), "test", "value=%u", uint64_t(42));
            assert(!kernel::logging::deferred);
            assert(transcript() == std::string(tags[level]) + " cpu=7 test: value=42\n");
            assert(vga_spans.front().color == expected[level]);
            for (size_t i = 1; i < vga_spans.size(); ++i)
                assert(vga_spans[i].color == Color::light_gray);
        }
        reset();
        kernel::debug::log_from_interrupt(kernel::debug::Level::warning, "test", "IRQ");
        assert(kernel::logging::deferred && transcript().empty() && pins == 0);
        assert(syscall(SYS_arch_prctl, ARCH_SET_GS, original_gs) == 0);
    }

    // Every record has multiple spans. Two competing producers must still
    // publish whole lines, rather than mixing prefixes with another body.
    reset();
    auto writer = [](char marker) {
        for (unsigned i = 0; i < 64; ++i) {
            kernel::console::Record record;
            kernel::console::write("tag", Color::yellow);
            record.printf(":%c\n", marker);
        }
        assert(pins == 0);
    };
    std::thread a(writer, 'a'), b(writer, 'b');
    a.join();
    b.join();
    const auto output = transcript();
    assert(output.size() == 128 * 6);
    for (size_t offset = 0; offset < output.size(); offset += 6)
        assert(output.substr(offset, 6) == "tag:a\n" || output.substr(offset, 6) == "tag:b\n");
    assert(pins == 0);
    std::puts("PASS: colored console formatting, chunk boundaries, level tags and atomic records");
}
