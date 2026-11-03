#include "../userspace/services/stream/buffer.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main() {
    using service::stream::Buffer;
    Buffer buffer;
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
    for (unsigned i = 0; i < Buffer::capacity / Buffer::transfer; ++i)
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
    puts("PASS: service stream leases, cancellation, abandonment, bounds and FIFO");
}
