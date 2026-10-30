#pragma once
#include <stddef.h>
#include <stdint.h>

namespace input::hid {
struct Keys {
    uint64_t words[4]{};

    bool contains(unsigned usage) const {
        return usage < 256 && (words[usage / 64] & (1ull << (usage % 64)));
    }

    void set(unsigned usage) {
        if (usage < 256)
            words[usage / 64] |= 1ull << (usage % 64);
    }
};

enum class Result { changed, unchanged, rollover, unrelated, malformed };

// Bounded HID report interpreter for keyboard usage page 7. Other collections
// remain opaque; no descriptor-provided offset is trusted before bit bounds.
class Keyboard {
public:
    bool parse(const uint8_t*, size_t);
    Result report(const uint8_t*, size_t, Keys&);
    void reset();
    // Return the complete output report size (including a nonzero report ID),
    // or zero when this ID has no safe, supported LED-only output layout.
    size_t leds(uint8_t id, uint8_t mask, uint8_t* output, size_t capacity) const;

private:
    struct Field {
        uint16_t offset = 0, count = 0, maximum = 0;
        uint8_t bits = 0, id = 0;
        bool variable = false;
        uint16_t usages[256]{};
    } fields_[32];

    struct Led {
        uint16_t offset = 0;
        uint8_t id = 0, usage = 0;
    } leds_[16];

    unsigned led_count_ = 0;
    uint32_t output_bits_[256]{};
    bool opaque_output_[256]{};
    unsigned count_ = 0;
    uint32_t input_bits_[256]{};
    bool ids_ = false, valid_ = false;
    Keys states_[256]{};
};
}
