// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "transactions.hpp"

namespace terminal_service {
Transactions::Delivery Transactions::begin_read(uint64_t connection, size_t size) {
    Delivery delivery;
    if (!connection) {
        delivery.status = Status::invalid;
        return delivery;
    }
    if (pending_) {
        delivery.status = Status::busy;
        return delivery;
    }
    // Never recycle a request identity, even across flush/cancel. Exhaustion
    // requires a fresh service binding; silently wrapping could accept stale ACKs.
    if (!next_) {
        delivery.status = Status::exhausted;
        return delivery;
    }
    const auto read =
        discipline_.peek(delivery.data, size < transfer_limit ? size : transfer_limit);
    if (!read.ready)
        return delivery;
    delivery.status = Status::ready;
    delivery.id = pending_ = next_++;
    connection_ = connection;
    delivery.bytes = read.bytes;
    delivery.idle = !read.bytes && !read.tokens;
    tokens_ = read.tokens;
    return delivery;
}

bool Transactions::finish_read(uint64_t connection, uint64_t id, bool delivered) {
    if (!connection || connection != connection_ || !id || id != pending_)
        return false;
    // The ledger holds the actual token count. A client cannot manufacture a
    // byte count to consume another record or submit a duplicate completion.
    const bool accepted = !delivered || discipline_.consume(tokens_);
    invalidate();
    return accepted;
}

bool Transactions::expose_read(uint64_t connection, uint64_t id) {
    if (!connection || connection != connection_ || !id || id != pending_)
        return false;
    exposed_ = true;
    return true;
}

bool Transactions::detach(uint64_t connection) {
    if (!connection || connection != connection_)
        return true;
    const bool accepted = !exposed_ || discipline_.consume(tokens_);
    invalidate();
    return accepted;
}

void Transactions::invalidate() {
    pending_ = 0;
    connection_ = 0;
    exposed_ = false;
    tokens_ = 0;
}

void Transactions::flush_input() {
    invalidate();
    discipline_.flush_input();
}

InputResult Transactions::input(uint8_t byte) {
    const auto result = discipline_.input(byte);
    if (result.result == Result::accepted && result.signal != Signal::none &&
        !discipline_.settings().no_flush)
        invalidate();
    return result;
}

Result Transactions::configure(const Settings& settings, bool flush) {
    // Configuration changes preserve an admitted snapshot unless they explicitly
    // flush it. A failed change must leave both settings and delivery intact.
    const auto result = discipline_.configure(settings, flush);
    if (result == Result::accepted && flush)
        invalidate();
    return result;
}
}
