#include <initializer_list>
#include "../userspace/services/nic/protocol.hpp"
#include <cassert>
#include <cstdio>
using namespace raw_nic;

int main() {
    uint8_t message[max_message]{};
    Header output{99, 9, 9, 9, 9};
    for (const auto op : {info, transmit, receive, queue_open}) {
        for (unsigned bytes = 0; bytes <= max_frame + 1; ++bytes) {
            Header h{op, 1, 1, bytes, 0};
            encode(message, h);
            const bool valid = op == transmit ? bytes >= 60 && bytes <= max_frame : op == queue_open ? bytes == 4 : bytes == 0;
            assert(decode(message, header_size + bytes, output) == valid);
        }
    }
    encode(message, {uint16_t(queue_open | reply), 1, 1, 16, 0});
    assert(decode(message, header_size + 16, output));
    assert(!decode(message, header_size + 8, output));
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
