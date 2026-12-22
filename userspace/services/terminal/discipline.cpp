// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "discipline.hpp"

namespace terminal_service {
void Discipline::append(uint16_t value) {
    queue_[(head_ + queued_++) % capacity] = value;
}

void Discipline::commit(bool eof) {
    for (size_t i = 0; i < used_; ++i)
        append(line_[i] | ((!eof && i + 1 == used_) ? boundary : 0));
    if (eof)
        append(eof_token);
    used_ = 0;
}

void Discipline::emit(uint8_t byte) {
    if (byte == '\n' && settings_.output_post && settings_.nl_to_crnl)
        output_[(output_head_ + output_used_++) % output_capacity] = '\r';
    output_[(output_head_ + output_used_++) % output_capacity] = byte;
}

unsigned Discipline::echo(uint8_t byte) {
    if (byte == '\n') {
        emit(byte);
        return 0;
    }
    if (byte == '\t') {
        // Preserve the existing console's fixed eight-space input tab policy.
        for (unsigned i = 0; i < 8; ++i)
            emit(' ');
        return 8;
    }
    if (byte >= 32 && byte < 127) {
        emit(byte);
        return 1;
    }
    if (settings_.echo_control && (byte < 32 || byte == 127)) {
        emit('^');
        emit(byte == 127 ? '?' : byte + 64);
        return 2;
    }
    return 0;
}

void Discipline::erase(unsigned width) {
    while (width--) {
        emit('\b');
        emit(' ');
        emit('\b');
    }
}

InputResult Discipline::input(uint8_t byte) {
    if (settings_.strip)
        byte &= 127;
    if (byte == '\r' && settings_.ignore_cr)
        return {Result::accepted};
    if (byte == '\r' && settings_.cr_to_nl)
        byte = '\n';
    else if (byte == '\n' && settings_.nl_to_cr)
        byte = '\r';
    const bool quoted = literal_;
    auto matches = [byte](uint8_t special) { return special && byte == special; };
    Signal signal = Signal::none;
    if (settings_.signals && !quoted) {
        if (matches(settings_.interrupt))
            signal = Signal::interrupt;
        else if (matches(settings_.quit))
            signal = Signal::quit;
        else if (matches(settings_.suspend))
            signal = Signal::suspend;
    }
    if (signal != Signal::none) {
        // Authority and foreground targeting belong to the adapter/kernel.
        // NOFLSH leaves both queued bytes and the unfinished line intact.
        if (!settings_.no_flush) {
            flush_input();
            flush_output();
        }
        return {Result::accepted, signal};
    }
    if (kill_remaining())
        return {Result::backpressure};

    if (!quoted && settings_.canonical && settings_.extensions && matches(settings_.literal_next)) {
        literal_ = true;
        return {Result::accepted};
    }
    const bool erase_key = !quoted && settings_.canonical && matches(settings_.erase);
    const bool kill_key = !quoted && settings_.canonical && matches(settings_.kill);
    const bool eof = !quoted && settings_.canonical && matches(settings_.eof);
    const bool delimiter = !quoted && (byte == '\n' || matches(settings_.eol));
    // Reserve worst-case echo space before mutating any state. This leaves
    // input retryable under backpressure. Full-line erases have their own
    // compact output run and do not need ordinary byte-queue space.
    size_t echo_space = 0, kill_erase = 0, kill_newline = 0;
    if (settings_.echo && !eof) {
        echo_space = 8;
        if (erase_key && settings_.erase_echo)
            echo_space = used_ ? 3 * widths_[used_ - 1] : 0;
        if (kill_key) {
            if (settings_.erase_echo)
                for (size_t i = 0; i < used_; ++i)
                    kill_erase += 3 * widths_[i];
            if (settings_.kill_echo)
                kill_newline = settings_.output_post && settings_.nl_to_crnl ? 2 : 1;
            echo_space = kill_erase + kill_newline;
            if (echo_space > output_capacity)
                echo_space = 0;
        }
    } else if (byte == '\n' && settings_.echo_newline)
        echo_space = 2;
    if (echo_space > output_capacity - output_used_)
        return {Result::backpressure};
    if (!erase_key && !kill_key) {
        const size_t needed = !settings_.canonical ? 1
                              : eof                ? used_ + 1
                              : delimiter          ? used_ + 1
                                                   : 0;
        const size_t limit = settings_.canonical ? capacity : capacity - 1;
        if (needed && (queued_ >= limit || needed > limit - queued_))
            return {Result::backpressure};
    }

    literal_ = false; // Consume quoting only after all capacity checks succeed.
    if (erase_key) {
        if (used_) {
            --used_;
            if (settings_.echo && settings_.erase_echo)
                erase(widths_[used_]);
            else if (settings_.echo)
                echo(byte);
        }
    } else if (kill_key) {
        used_ = 0;
        if (kill_erase + kill_newline > output_capacity) {
            kill_erase_ = kill_erase;
            kill_newline_ = kill_newline;
        } else {
            erase(kill_erase / 3);
            if (kill_newline)
                emit('\n');
        }
    } else if (eof) {
        commit(true);
    } else if (settings_.canonical) {
        // Reserve one byte for the delimiter; excess ordinary bytes are ignored,
        // matching the bounded console policy, without echoing invisible input.
        if (used_ < line_capacity && (delimiter || used_ < line_capacity - 1)) {
            line_[used_] = byte;
            widths_[used_++] =
                (settings_.echo || (byte == '\n' && settings_.echo_newline)) ? echo(byte) : 0;
        }
        if (delimiter)
            commit(false);
    } else {
        append(byte);
        if (settings_.echo || (byte == '\n' && settings_.echo_newline))
            echo(byte);
    }
    return {Result::accepted};
}

Result Discipline::configure(const Settings& next, bool flush) {
    if (next.minimum > 1)
        return Result::invalid;
    if (!flush && settings_.canonical && !next.canonical && used_ > capacity - queued_)
        return Result::backpressure;
    if (flush)
        flush_input();
    if (settings_.canonical && !next.canonical)
        commit(false);
    if (!next.extensions || !next.canonical)
        literal_ = false;
    settings_ = next;
    return Result::accepted;
}

bool Discipline::readable() const {
    return queued_ || (!settings_.canonical && !settings_.minimum);
}

Discipline::Read Discipline::peek(uint8_t* destination, size_t size) const {
    Read result{0, 0, !size || readable()};
    if (!size)
        return result;
    bool ended_line = false;
    while (result.tokens < queued_ && result.bytes < size) {
        const auto token = queue_[(head_ + result.tokens++) % capacity];
        if (token == eof_token)
            break;
        destination[result.bytes++] = uint8_t(token);
        if (settings_.canonical && (token & boundary)) {
            ended_line = true;
            break;
        }
    }
    // EOF terminating a nonempty line accompanies that read, not a second EOF.
    if (!ended_line && result.tokens < queued_ && result.bytes == size &&
        queue_[(head_ + result.tokens) % capacity] == eof_token)
        ++result.tokens;
    return result;
}

bool Discipline::consume(size_t tokens) {
    if (tokens > queued_)
        return false;
    head_ = (head_ + tokens) % capacity;
    queued_ -= tokens;
    return true;
}

size_t Discipline::output(uint8_t* destination, size_t size) const {
    const auto count = size < output_used_ ? size : output_used_;
    for (size_t i = 0; i < count; ++i)
        destination[i] = output_[(output_head_ + i) % output_capacity];
    const auto remaining = kill_remaining();
    const auto tail = size - count < remaining ? size - count : remaining;
    for (size_t i = 0; i < tail; ++i) {
        const auto offset = kill_sent_ + i;
        destination[count + i] = offset < kill_erase_                          ? "\b \b"[offset % 3]
                                 : kill_newline_ == 2 && offset == kill_erase_ ? '\r'
                                                                               : '\n';
    }
    return count + tail;
}

bool Discipline::consume_output(size_t bytes) {
    if (bytes > output_used_ + kill_remaining())
        return false;
    const auto queued = bytes < output_used_ ? bytes : output_used_;
    output_head_ = (output_head_ + queued) % output_capacity;
    output_used_ -= queued;
    kill_sent_ += bytes - queued;
    if (!kill_remaining())
        kill_erase_ = kill_newline_ = kill_sent_ = 0;
    return true;
}

size_t Discipline::write(const uint8_t* source, size_t size) {
    if (kill_remaining())
        return 0;
    size_t done = 0;
    while (done < size) {
        const size_t needed =
            source[done] == '\n' && settings_.output_post && settings_.nl_to_crnl ? 2 : 1;
        if (needed > output_capacity - output_used_)
            break;
        emit(source[done++]);
    }
    return done;
}

void Discipline::flush_input() {
    literal_ = false;
    head_ = queued_ = used_ = 0;
}

void Discipline::flush_output() {
    output_head_ = output_used_ = 0;
    kill_erase_ = kill_newline_ = kill_sent_ = 0;
}

void Discipline::lost_input() {
    literal_ = false;
    used_ = 0;
}
}
