// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/diagnostic_log.hpp>
#include <kernel/diagnostic.hpp>
#include <kernel/console.hpp>
#include <kernel/memory.hpp>
#include <cassert>
#include <cstdio>
#include <string>
#include <thread>

using kernel::diagnostic::BootLog;

namespace {
std::string screen, serial_output;

std::string read_all(BootLog& log, BootLog::Window window) {
    std::string result;
    while (window.begin < window.end) {
        char bytes[BootLog::max_read];
        size_t count;
        assert(log.read(window.begin, bytes, window.end - window.begin, count) ==
               BootLog::Result::ok);
        assert(count);
        result.append(bytes, count);
        window.begin += count;
    }
    return result;
}
}

// Exercise the production early/fatal diagnostic path with hosted sinks. It
// must not acquire console records, touch GS, allocate, or require a clock.
namespace kernel::console {
void write(const char* text, Color) {
    diagnostic::capture(text);
}

void printf(const char*, ...) {}
}

namespace kernel::memory {
const BootInfo& boot_information() {
    static BootInfo boot;
    return boot;
}

bool BootInfo::argument(const char*, ByteView& out) const {
    out = {};
    return true;
}
}

namespace kernel::display {
void write(const char* text, console::Color) {
    screen += text;
}

void freeze_with_message(const char* text) {
    screen += text;
}
}

namespace kernel::serial {
void write(const char* text, console::Color) {
    serial_output += text;
}
}

int main() {
    BootLog log;
    BootLog::Window window;
    assert(log.window(window) && window.begin == 0 && window.end == 0);
    log.append("early\n");
    assert(log.window(window) && read_all(log, window) == "early\n");

    std::string reference = "early\n";
    for (unsigned i = 0; i < 1000; ++i) {
        const auto text = std::to_string(i) + std::string(90, char('a' + i % 26)) + "\n";
        reference += text;
        log.append(text.c_str());
    }
    assert(log.window(window));
    assert(window.begin == reference.size() - BootLog::early_capacity);
    assert(read_all(log, window) == reference.substr(window.begin));
    char bytes[BootLog::max_read];
    size_t copied = 42;
    assert(log.read(0, bytes, sizeof(bytes), copied) == BootLog::Result::overwritten && !copied);
    assert(log.read(window.end + 1, bytes, sizeof(bytes), copied) == BootLog::Result::overwritten);
    assert(log.read(window.end, bytes, sizeof(bytes), copied) == BootLog::Result::ok && !copied);

    const auto retained = window.begin;
    std::string expanded(BootLog::early_capacity * 2, '\0');
    assert(log.grow(expanded.data(), expanded.size()));
    assert(log.window(window) && window.begin == retained &&
           read_all(log, window) == reference.substr(retained));
    assert(log.read(0, bytes, sizeof(bytes), copied) == BootLog::Result::overwritten);

    // A malformed/unusually long write cannot consume unbounded capture time.
    const auto old_end = window.end;
    log.append(std::string(BootLog::max_append + 1, 'z').c_str());
    assert(log.window(window) && window.end == old_end + BootLog::max_append);
    assert(window.limited_spans == 1);

    const auto sealed_end = window.end;
    log.seal();
    log.append("after seal");
    assert(log.window(window) && window.end == sealed_end);

    BootLog concurrent;
    constexpr unsigned rounds = 10000, width = 128;
    auto writer = [&](char value) {
        const std::string text(width, value);
        for (unsigned i = 0; i < rounds; ++i)
            concurrent.append(text.c_str());
    };
    std::thread a(writer, 'a'), b(writer, 'b');
    a.join();
    b.join();
    assert(concurrent.window(window));
    assert(window.end / width + window.dropped_spans == 2 * rounds);
    const auto result = read_all(concurrent, window);
    for (size_t i = 0; i < result.size(); i += width)
        assert(result.substr(i, width) == std::string(width, result[i]));

    kernel::diagnostic::begin();
    kernel::diagnostic::checkpoint("05 hosted checkpoint");
    kernel::diagnostic::display_ready();
    assert(screen.find("00 kernel entry") != std::string::npos);
    assert(screen.find("05 hosted checkpoint") != std::string::npos);
    kernel::diagnostic::fatal_exception(2, 17, 0xabcdef, 0x1234);
    const std::string fatal = kernel::diagnostic::fatal_message();
    assert(fatal.find("phase=05 hosted checkpoint") != std::string::npos);
    assert(fatal.find("vector=0x0000000000000002 error=0x0000000000000011") != std::string::npos);
    assert(fatal.find("rip=0x0000000000abcdef cr2=0x0000000000001234") != std::string::npos);
    assert(serial_output == fatal);
    assert(kernel::diagnostic::fatal("fixture", "second fault"));
    assert(kernel::diagnostic::fatal_message() == fatal);
    assert(serial_output == fatal);
    std::puts(
        "PASS: bounded transcript, wraparound, stale readers, contention and first-fatal retention");
}
