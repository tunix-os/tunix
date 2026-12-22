// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "discipline.hpp"

namespace terminal_service {
// Private service ledger, serialized by the terminal owner. IDs correlate
// delivery only; they grant no process or foreground authority. The transport
// adapter must authenticate its connection before calling these methods.
class Transactions {
public:
    static constexpr size_t transfer_limit = 256;
    enum class Status { ready, pending, busy, exhausted, invalid };

    struct Delivery {
        Status status = Status::pending;
        uint64_t id = 0;
        size_t bytes = 0;
        bool idle = false; // VMIN=0 without data, distinct from consuming EOF.
        uint8_t data[transfer_limit]{};
    };

    // Connection is supplied by the trusted transport enrollment, NEVER copied
    // from a request field. Zero is reserved for an unauthenticated caller.
    Delivery begin_read(uint64_t connection, size_t bytes);
    bool finish_read(uint64_t connection, uint64_t id, bool delivered);
    // Mark BEFORE making a direct response visible. A disconnect after exposure
    // has an uncertain outcome; never replay those bytes to a new connection.
    bool expose_read(uint64_t connection, uint64_t id);
    // Stop admission and drain response publication before detaching. Unexposed
    // snapshots preserve input; exposed, unacknowledged snapshots consume it.
    bool detach(uint64_t connection);
    InputResult input(uint8_t byte);
    Result configure(const Settings& settings, bool flush);
    void flush_input();

    void flush_output() {
        discipline_.flush_output();
    }

    void lost_input() {
        discipline_.lost_input();
    }

    size_t write(const uint8_t* bytes, size_t size) {
        return discipline_.write(bytes, size);
    }

    size_t output(uint8_t* bytes, size_t size) const {
        return discipline_.output(bytes, size);
    }

    bool consume_output(size_t bytes) {
        return discipline_.consume_output(bytes);
    }

    bool readable() const {
        // A reserved snapshot occupies the sole read credit. The adapter must
        // republish readiness when ACK, cancellation or withdrawal releases it.
        return !pending_ && discipline_.readable();
    }

    bool input_writable() const {
        return discipline_.input_writable();
    }

    bool output_writable() const {
        return discipline_.output_writable();
    }

    const Settings& settings() const {
        return discipline_.settings();
    }

private:
    Discipline discipline_;
    uint64_t next_ = 1, pending_ = 0;
    uint64_t connection_ = 0;
    bool exposed_ = false;
    size_t tokens_ = 0;
    void invalidate();
};
}
