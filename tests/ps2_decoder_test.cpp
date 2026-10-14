#include <kernel/ps2_decoder.hpp>
#include <cassert>
#include <cstdio>

int main() {
    using kernel::keyboard::Decoder;
    Decoder decoder;
    assert(decoder.feed(0x1c) == 'a');
    assert(decoder.feed(0xf0) == -1 && decoder.feed(0x1c) == -1);
    assert(decoder.feed(0x12) == -1 && decoder.feed(0x59) == -1);
    assert(decoder.feed(0x1c) == 'A');
    assert(decoder.feed(0xf0) == -1 && decoder.feed(0x12) == -1);
    assert(decoder.feed(0x1c) == 'A'); // Releasing one Shift leaves the other held.
    assert(decoder.feed(0xf0) == -1 && decoder.feed(0x59) == -1);
    assert(decoder.feed(0x58) == -1 &&
           decoder.feed(0x58) == -1); // Typematic Caps Lock does not toggle twice.
    assert(decoder.feed(0x1c) == 'A' && decoder.feed(0x16) == '1');
    assert(decoder.feed(0x12) == -1);
    assert(decoder.feed(0x1c) == 'a' && decoder.feed(0x16) == '!');
    assert(decoder.feed(0xf0) == -1 && decoder.feed(0x12) == -1);
    assert(decoder.feed(0x14) == -1 && decoder.feed(0x23) == 4); // Ctrl-D.
    assert(decoder.feed(0xf0) == -1 && decoder.feed(0x14) == -1);
    assert(decoder.feed(0xe0) == -1 && decoder.feed(0x14) == -1); // Independent right Ctrl.
    assert(decoder.feed(0x3c) == 21);
    assert(decoder.feed(0xe0) == -1 && decoder.feed(0xf0) == -1 && decoder.feed(0x14) == -1);
    assert(decoder.feed(0xe0) == -1 && decoder.feed(0x5a) == '\r');
    assert(decoder.feed(0xe0) == -1 && decoder.feed(0x12) == -1); // PrintScreen's fake Shift.
    assert(decoder.feed(0x16) == '1');
    const uint8_t pause[]{0xe1, 0x14, 0x77, 0xe1, 0xf0, 0x14, 0xf0, 0x77};
    for (auto code : pause)
        assert(decoder.feed(code) == -1);
    assert(decoder.feed(0x66) == 127);
    assert(decoder.feed(0xff) == -1 && decoder.feed(0xfa) == -1);
    assert(decoder.feed(0x14) == -1 && decoder.feed(0x29) == 0);
    decoder.reset();
    assert(decoder.feed(0x1c) == 'a');
    // Exercise arbitrary malformed bytes under the sanitizer. Reset periodically
    // to ensure unfinished prefixes cannot survive device resynchronization.
    uint32_t random = 1;
    for (unsigned i = 0; i < 100000; ++i) {
        random = random * 1664525u + 1013904223u;
        decoder.feed(uint8_t(random >> 24));
        if (!(i % 257))
            decoder.reset();
    }
    puts("PASS: PS/2 set-2 decoder modifiers, prefixes, recovery and malformed input");
}
