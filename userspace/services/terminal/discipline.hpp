// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace terminal_service {
// Service-private configuration. The transport adapter validates the native
// termios record before translating it; the engine has no kernel/header ABI.
struct Settings {
    bool canonical = true, echo = true, erase_echo = true, kill_echo = true;
    bool echo_newline = false, cr_to_nl = true, output_post = true, nl_to_crnl = true;
    bool signals = true, no_flush = false;
    bool ignore_cr = false, nl_to_cr = false, strip = false;
    bool extensions = false, echo_control = false;
    uint8_t eof = 4, erase = 127, kill = 21, eol = 0;
    uint8_t interrupt = 3, quit = 28, suspend = 26;
    uint8_t literal_next = 22;
    uint8_t minimum = 1; // Initial noncanonical contract: VMIN 0/1, VTIME 0.
};

enum class Signal : uint8_t { none, interrupt, quit, suspend };
enum class Result : uint8_t { accepted, backpressure, invalid };

struct InputResult {
    Result result;
    Signal signal = Signal::none;
};

// One owner serializes this engine per terminal. No allocation, locks, syscalls,
// process IDs or authority decisions occur here. The adapter must reserve event
// credit BEFORE accepting input that can return a signal event.
class Discipline {
public:
    static constexpr size_t capacity = 4096, line_capacity = capacity, output_capacity = 8192;

    const Settings& settings() const {
        return settings_;
    }

    Result configure(const Settings& next, bool flush);
    InputResult input(uint8_t byte);
    bool readable() const;

    /// Conservative one-byte admission hints; actual input remains transactional.
    bool input_writable() const {
        return !kill_remaining() &&
               (settings_.canonical ? capacity - queued_ > used_ : queued_ < capacity - 1) &&
               (!settings_.echo || output_capacity - output_used_ >= 8);
    }

    bool output_writable() const {
        return !kill_remaining() && output_capacity - output_used_ >= 2;
    }

    // Peek then acknowledge: a failed client copy or cancelled request must not
    // consume queued input. The single owner must serialize peek/consume with
    // input and configuration/flush requests. Tokens are private, never trusted
    // from a client. Zero-byte reads must not consume an EOF marker.
    struct Read {
        size_t bytes = 0, tokens = 0;
        bool ready = false;
    };

    Read peek(uint8_t* destination, size_t size) const;
    bool consume(size_t tokens);
    size_t output(uint8_t* destination, size_t size) const;
    bool consume_output(size_t bytes);
    size_t write(const uint8_t* source, size_t size);
    void flush_input();
    void flush_output();
    void lost_input(); // Drop only the unfinished line after keyboard overflow.

private:
    static constexpr uint16_t eof_token = 256, boundary = 512;
    Settings settings_{};
    uint16_t queue_[capacity]{};
    uint8_t line_[line_capacity]{}, widths_[line_capacity]{}, output_[output_capacity]{};
    size_t head_ = 0, queued_ = 0, used_ = 0;
    size_t output_head_ = 0, output_used_ = 0;
    // A full-line erase can expand well beyond the ordinary output queue.
    // Keep its ordered echo as a run instead of materializing every byte.
    size_t kill_erase_ = 0, kill_newline_ = 0, kill_sent_ = 0;

    size_t kill_remaining() const {
        return kill_erase_ + kill_newline_ - kill_sent_;
    }

    bool literal_ = false; ///< IEXTEN/VLNEXT quotes exactly one input byte.
    void append(uint16_t value);
    void commit(bool eof);
    void emit(uint8_t byte);
    unsigned echo(uint8_t byte);
    void erase(unsigned width);
};
}
