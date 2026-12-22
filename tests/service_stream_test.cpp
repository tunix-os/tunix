// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/stream/buffer.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main() {
    using service::stream::Buffer;
    constexpr unsigned limit = 4096;
    Buffer buffer(limit);
    Buffer::Delivery a{}, b{};
    assert(!buffer.readable() && buffer.writable());
    assert(!buffer.begin(2, 1, 0, a));
    const uint8_t text[]{'a', 'b', 'c', 'd'};
    assert(buffer.write(text, 4) == 4);
    assert(buffer.begin(2, 3, 0, a) && a.size == 3 && !memcmp(a.data, text, 3));
    assert(!buffer.readable() && !buffer.begin(3, 1, 0, b));
    assert(!buffer.ack(3, a.token, true) && !buffer.ack(2, a.token + 1, true));
    assert(buffer.ack(2, a.token, false) && buffer.readable());
    assert(buffer.begin(3, 4, 0, b) && b.size == 4 && b.token != a.token);
    assert(!buffer.ack(2, a.token, true));
    assert(buffer.ack(3, b.token, true) && !buffer.readable());
    uint8_t full[Buffer::transfer]{};
    for (unsigned i = 0; i < limit / Buffer::transfer; ++i)
        assert(buffer.write(full, sizeof(full)) == sizeof(full));
    assert(!buffer.writable() && !buffer.write(text, 4));
    assert(buffer.begin(2, 256, 10, a));
    assert(!buffer.expire(5000000009ull) && buffer.expire(5000000010ull));
    assert(!buffer.ack(2, a.token, false) && buffer.writable());
    assert(buffer.begin(4, 256, 11, a));
    buffer.detach(3);
    assert(!buffer.readable());
    buffer.detach(4);
    assert(buffer.readable());
    for (unsigned i = 0; i < 20; ++i) {
        if (buffer.begin(2, 256, 0, a))
            assert(buffer.ack(2, a.token, true));
    }
    assert(!buffer.readable());
    assert(buffer.write(text, 4) == 4 && buffer.begin(2, 4, 0, a));
    assert(!memcmp(a.data, text, 4)); // Wrapped ring preserves FIFO order.
    Buffer growing;
    uint8_t packet[Buffer::transfer];
    for (unsigned chunk = 0; chunk < 200; ++chunk) {
        memset(packet, chunk, sizeof(packet));
        assert(growing.write(packet, sizeof(packet)) == sizeof(packet));
        if (!chunk)
            assert(growing.begin(7, sizeof(packet), 0, a));
    }
    assert(a.data[0] == 0 && growing.ack(7, a.token, true));
    for (unsigned chunk = 1; chunk < 200; ++chunk) {
        assert(growing.begin(7, sizeof(packet), 0, a) && a.size == sizeof(packet));
        for (auto byte : a.data)
            assert(byte == chunk);
        assert(growing.ack(7, a.token, true));
    }
    assert(!growing.readable());
    puts("PASS: service stream leases, cancellation, abandonment, bounds and FIFO");
}
