// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include "../userspace/services/nic/protocol.hpp"
#include <cassert>
#include <cstdio>
using namespace raw_nic;

int main() {
    uint8_t message[max_message]{};
    Header output{99, 9, 9, 9, 9};
    for (const auto op : {info, transmit, receive, queue_open, queue_geometry, statistics,
                          moderation, counters, rx_pressure, rx_latency}) {
        for (unsigned bytes = 0; bytes <= max_frame + 1; ++bytes) {
            Header h{op, 1, 1, bytes, 0};
            encode(message, h);
            const bool valid = op == rx_pressure ? bytes <= 1
                               : op == transmit  ? bytes >= 60 && bytes <= max_frame
                               : (op == queue_open || op == queue_geometry) ? bytes == 4
                               : op == moderation ? (bytes == 0 || bytes == 2)
                                                  : bytes == 0;
            assert(decode(message, header_size + bytes, output) == valid);
        }
    }
    for (const auto op : {queue_open, queue_geometry}) {
        encode(message, {uint16_t(op | reply), 1, 1, 16, 0});
        assert(decode(message, header_size + 16, output));
        assert(!decode(message, header_size + 8, output));
    }
    for (unsigned n = 0; n <= 49; ++n) {
        encode(message, {uint16_t(statistics | reply), 1, 1, n, 0});
        assert(decode(message, header_size + n, output) == (n == 48));
    }
    for (unsigned n = 0; n <= 3; ++n) {
        encode(message, {uint16_t(moderation | reply), 1, 1, n, 0});
        assert(decode(message, header_size + n, output) == (n == 2));
    }
    for (const auto op : {counters, rx_pressure, rx_latency}) {
        for (unsigned bytes = 0; bytes <= 73; ++bytes) {
            encode(message, {uint16_t(op | reply), 1, 1, bytes, 0});
            assert(decode(message, header_size + bytes, output) ==
                   (bytes == (op == rx_latency ? 72u : 24u)));
        }
    }
    const Header good{info, 1, 1, 0, 0};
    encode(message, good);
    for (unsigned bytes = 0; bytes < header_size; ++bytes)
        assert(!decode(message, bytes, output));
    for (unsigned offset : {0u, 4u, 6u, 8u, 16u, 24u, 28u}) {
        encode(message, good);
        message[offset] ^= 1;
        output = {99, 9, 9, 9, 9};
        assert(!decode(message, header_size, output));
        assert(output.operation == 99 && output.instance == 9); // Failure never publishes output.
    }
    encode(message, {uint16_t(info | reply), 1, 1, 8, 0});
    assert(decode(message, header_size + 8, output));
    assert(!decode(message, header_size + 7, output));
    encode(message, {uint16_t(receive | reply), 1, 1, 59, 0});
    assert(!decode(message, header_size + 59, output));
    encode(message, {uint16_t(receive | reply), 1, 1, 0, 5});
    assert(decode(message, header_size, output));
    puts("PASS: raw NIC protocol bounds, framing, operation lengths and transactional decode");
}
