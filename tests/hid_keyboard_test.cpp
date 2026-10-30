#include "../userspace/services/input/hid/keyboard.hpp"
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>
using namespace input::hid;
// Standard six-key array plus eight modifier bits, with LED output padding.
constexpr uint8_t boot[]{0x05, 1, 0x09, 6,    0xa1, 1, 0x05, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0,
                         0x25, 1, 0x75, 1,    0x95, 8, 0x81, 2, 0x95, 1,    0x75, 8,    0x81, 1,
                         0x95, 5, 0x75, 1,    0x05, 8, 0x19, 1, 0x29, 5,    0x91, 2,    0x95, 1,
                         0x75, 3, 0x91, 1,    0x95, 6, 0x75, 8, 0x15, 0,    0x25, 0x65, 0x05, 7,
                         0x19, 0, 0x29, 0x65, 0x81, 0, 0xc0};

int main() {
    auto keyboard = std::make_unique<Keyboard>();
    Keys keys;
    uint8_t report[8]{2, 0, 4};
    assert(keyboard->parse(boot, sizeof(boot)));
    uint8_t led[8]{};
    assert(keyboard->leds(0, 3, led, sizeof(led)) == 1 && led[0] == 3);
    assert(!keyboard->leds(1, 3, led, sizeof(led)));
    assert(keyboard->report(report, 8, keys) == Result::changed && keys.contains(4) &&
           keys.contains(0xe1));
    assert(keyboard->report(report, 8, keys) == Result::unchanged);
    report[2] = 1;
    assert(keyboard->report(report, 8, keys) == Result::rollover);
    report[2] = 4;
    assert(keyboard->report(report, 8, keys) ==
           Result::unchanged); // Rollover does not release keys.
    report[2] = 255;
    assert(keyboard->report(report, 8, keys) == Result::malformed);
    report[2] = 0;
    report[0] = 0;
    assert(keyboard->report(report, 7, keys) == Result::malformed);
    assert(keyboard->report(report, 8, keys) == Result::changed && !keys.contains(4));
    for (unsigned length = 0; length < sizeof(boot); ++length)
        assert(!keyboard->parse(boot, length));
    std::vector<uint8_t> ids{0x85, 7};
    ids.insert(ids.end(), boot, boot + sizeof(boot));
    assert(keyboard->parse(ids.data(), ids.size()));
    assert(keyboard->leds(7, 2, led, sizeof(led)) == 2 && led[0] == 7 && led[1] == 2);
    uint8_t numbered[9]{7, 0, 0, 5};
    assert(keyboard->report(numbered, 9, keys) == Result::changed && keys.contains(5));
    numbered[0] = 8;
    assert(keyboard->report(numbered, 9, keys) == Result::unrelated);
    // Keyboard bitmap starts at a non-byte-aligned bit offset.
    constexpr uint8_t bitmap[]{5,    1, 9,    6, 0xa1, 1, 5,    7, 0x75, 3,
                               0x95, 1, 0x81, 1, 0x15, 0, 0x25, 1, 0x75, 1,
                               0x95, 4, 0x19, 4, 0x29, 7, 0x81, 2, 0xc0};
    assert(keyboard->parse(bitmap, sizeof(bitmap)));
    uint8_t b = 0x48;
    assert(keyboard->report(&b, 1, keys) == Result::changed && keys.contains(4) &&
           keys.contains(7));
    // Malformed global stack, long item and oversized field bounds.
    for (auto bad :
         {std::vector<uint8_t>{0xb4}, std::vector<uint8_t>{0xfe, 0, 0},
          std::vector<uint8_t>{0x85, 0}, std::vector<uint8_t>{0xa4, 0xa4, 0xa4, 0xa4, 0xa4}})
        assert(!keyboard->parse(bad.data(), bad.size()));
    assert(keyboard->report(report, 8, keys) == Result::malformed);
    // Every one-byte mutation must remain bounded even when it is valid HID.
    for (unsigned i = 0; i < sizeof(boot); ++i)
        for (unsigned value = 0; value < 256; ++value) {
            std::vector<uint8_t> mutation(boot, boot + sizeof(boot));
            mutation[i] = value;
            if (keyboard->parse(mutation.data(), mutation.size()))
                keyboard->report(report, 8, keys);
        }
    puts(
        "PASS: HID keyboard arrays, modifiers, bitmap offsets, IDs, rollover and malformed bounds");
}
