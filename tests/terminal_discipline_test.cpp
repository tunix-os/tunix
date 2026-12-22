// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/terminal/discipline.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>

using namespace terminal_service;

namespace {
void feed(Discipline& d, const char* text) {
    while (*text)
        assert(d.input(uint8_t(*text++)).result == Result::accepted);
}

void line(Discipline& d, const char* text) {
    uint8_t buffer[512]{};
    auto r = d.peek(buffer, sizeof(buffer));
    assert(r.ready && r.bytes == strlen(text) && !memcmp(buffer, text, r.bytes));
    // Peeking twice models delivery retry after an interrupted/failed copy.
    auto again = d.peek(buffer, sizeof(buffer));
    assert(again.bytes == r.bytes && again.tokens == r.tokens);
    assert(d.consume(r.tokens));
}
}

int main() {
    Discipline d;
    feed(d, "abc\177d\nsecond\n");
    line(d, "abd\n");
    line(d, "second\n");
    assert(!d.readable());
    {
        Discipline quoted;
        auto settings = quoted.settings();
        settings.extensions = true;
        settings.echo_control = true;
        assert(quoted.configure(settings, false) == Result::accepted);
        feed(quoted, "\026\003\026\177\n");
        line(quoted, "\003\177\n");
        // A quoted signal byte is ordinary data; a later unquoted byte signals.
        assert(quoted.input(3).signal == Signal::interrupt);
        settings.ignore_cr = true;
        settings.nl_to_cr = true;
        settings.canonical = false;
        settings.strip = true;
        assert(quoted.configure(settings, true) == Result::accepted);
        assert(quoted.input('\r').result == Result::accepted && !quoted.readable());
        assert(quoted.input('\n').result == Result::accepted);
        assert(quoted.input(0xe1).result == Result::accepted);
        uint8_t input[2];
        const auto read = quoted.peek(input, sizeof(input));
        assert(read.ready && read.bytes == 2 && input[0] == '\r' && input[1] == 'a');
    }
    feed(d, "first\025next\n");
    line(d, "next\n");
    feed(d, "partial\004");
    line(d, "partial");
    assert(!d.readable());
    feed(d, "\004");
    auto zero = d.peek(nullptr, 0);
    assert(zero.ready && !zero.tokens);
    line(d, "");
    assert(!d.readable());

    // A read ending exactly at newline must not eat the next empty EOF record.
    feed(d, "x\n\004");
    uint8_t bytes[Discipline::output_capacity]{};
    auto r = d.peek(bytes, 2);
    assert(r.bytes == 2 && r.tokens == 2 && d.consume(r.tokens));
    line(d, "");
    feed(d, "abcd\004");
    r = d.peek(bytes, 2);
    assert(r.bytes == 2 && r.tokens == 2 && d.consume(r.tokens));
    r = d.peek(bytes, 2);
    assert(r.bytes == 2 && r.tokens == 3 && d.consume(r.tokens));
    assert(!d.readable());

    // Signal generation is a service event, independent of canonical input.
    feed(d, "unfinished");
    assert(d.input(3).signal == Signal::interrupt);
    assert(!d.readable() && d.output(bytes, sizeof(bytes)) == 0);
    auto config = d.settings();
    config.no_flush = true;
    assert(d.configure(config, false) == Result::accepted);
    feed(d, "retained");
    assert(d.input(26).signal == Signal::suspend);
    feed(d, "\n");
    line(d, "retained\n");
    config.canonical = false;
    config.echo = false;
    assert(d.configure(config, true) == Result::accepted);
    assert(d.input(28).signal == Signal::quit);
    config.signals = false;
    assert(d.configure(config, false) == Result::accepted);
    assert(d.input(0).result == Result::accepted);
    assert(d.input(3).signal == Signal::none);
    r = d.peek(bytes, sizeof(bytes));
    assert(r.bytes == 2 && bytes[0] == 0 && bytes[1] == 3 && d.consume(r.tokens));
    config.minimum = 0;
    assert(d.configure(config, false) == Result::accepted && d.readable());
    r = d.peek(bytes, sizeof(bytes));
    assert(r.ready && !r.bytes && !r.tokens);
    config.minimum = 2;
    assert(d.configure(config, false) == Result::invalid);
    config.minimum = 1;
    assert(d.configure(config, false) == Result::accepted);

    // Full noncanonical queues are retryable and never overwrite unread bytes.
    for (size_t i = 0; i < Discipline::capacity - 1; ++i)
        assert(d.input('a').result == Result::accepted);
    assert(d.input('b').result == Result::backpressure);
    assert(!d.consume(Discipline::capacity + 1));
    assert(d.consume(1));
    assert(d.input('b').result == Result::accepted);
    d.flush_input();
    config.canonical = true;
    assert(d.configure(config, false) == Result::accepted);
    feed(d, "pending");
    config.canonical = false;
    assert(d.configure(config, false) == Result::accepted);
    line(d, "pending");

    // Output expansion never consumes a source byte without space for its CRLF.
    d.flush_output();
    memset(bytes, 'x', sizeof(bytes));
    assert(d.write(bytes, sizeof(bytes) - 1) == sizeof(bytes) - 1);
    const uint8_t newline = '\n';
    assert(!d.write(&newline, 1));
    assert(d.consume_output(1));
    assert(d.write(&newline, 1) == 1);
    assert(d.output(bytes, sizeof(bytes)) == sizeof(bytes));
    assert(bytes[sizeof(bytes) - 2] == '\r' && bytes[sizeof(bytes) - 1] == '\n');
    d.flush_output();

    // Maximum canonical input reserves its last byte for the line delimiter.
    config = Settings{};
    config.echo = false;
    assert(d.configure(config, true) == Result::accepted);
    for (size_t i = 0; i < Discipline::line_capacity - 1; ++i)
        assert(d.input('a').result == Result::accepted);
    assert(d.input('x').result == Result::accepted && !d.readable());
    assert(d.input('\n').result == Result::accepted);
    r = d.peek(bytes, sizeof(bytes));
    assert(r.bytes == Discipline::line_capacity && bytes[r.bytes - 1] == '\n');
    for (size_t i = 0; i < r.bytes - 1; ++i)
        assert(bytes[i] == 'a');
    assert(d.consume(r.tokens));

    // Erasing a full line of tabs can emit more than the byte queue can hold.
    config = Settings{};
    assert(d.configure(config, true) == Result::accepted);
    for (size_t i = 0; i < Discipline::line_capacity - 1; ++i) {
        feed(d, "\t");
        d.flush_output();
    }
    const uint8_t prefix = 'X';
    assert(d.write(&prefix, 1) == 1);
    assert(d.input(21).result == Result::accepted);
    assert(d.input('a').result == Result::backpressure && !d.input_writable() &&
           !d.output_writable() && !d.write(&prefix, 1));
    constexpr size_t erase_bytes = 3 * 8 * (Discipline::line_capacity - 1);
    size_t at = 0;
    while (const auto count = d.output(bytes, 999)) {
        for (size_t i = 0; i < count; ++i, ++at) {
            const auto expected = at == 0                 ? 'X'
                                  : at <= erase_bytes     ? "\b \b"[(at - 1) % 3]
                                  : at == erase_bytes + 1 ? '\r'
                                                          : '\n';
            assert(bytes[i] == expected);
        }
        assert(d.consume_output(count));
    }
    assert(at == erase_bytes + 3 && d.input_writable() && d.output_writable());
    feed(d, "overflow");
    d.lost_input();
    feed(d, "clean\n");
    line(d, "clean\n");

    // A full output queue must leave canonical input unmodified until retry.
    d.flush_input();
    d.flush_output();
    memset(bytes, 'z', sizeof(bytes));
    assert(d.write(bytes, sizeof(bytes)) == sizeof(bytes));
    assert(d.input('a').result == Result::backpressure && !d.readable());
    d.flush_output();
    feed(d, "b\n");
    line(d, "b\n");

    // A mode change that would publish pending input cannot overrun a full
    // queue, nor partially apply the settings before returning backpressure.
    config.canonical = false;
    config.echo = false;
    assert(d.configure(config, true) == Result::accepted);
    for (size_t i = 0; i < Discipline::capacity - 1; ++i)
        assert(d.input('q').result == Result::accepted);
    config.canonical = true;
    assert(d.configure(config, false) == Result::accepted);
    feed(d, "pending");
    config.canonical = false;
    assert(d.configure(config, false) == Result::backpressure && d.settings().canonical);
    assert(d.consume(Discipline::capacity - 1));
    assert(d.configure(config, false) == Result::accepted);
    line(d, "pending");
    config.canonical = true;

    // Repeated wraparound through the production queues under sanitizers.
    config.echo = false;
    assert(d.configure(config, true) == Result::accepted);
    for (unsigned i = 0; i < 10000; ++i) {
        feed(d, "wrap\n");
        line(d, "wrap\n");
    }
    puts("PASS: userspace terminal discipline editing/signals/queues/acknowledgment");
}
