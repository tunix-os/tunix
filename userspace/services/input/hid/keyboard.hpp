// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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

    void unset(unsigned usage) {
        if (usage < 256)
            words[usage / 64] &= ~(1ull << (usage % 64));
    }
};

enum class Result { changed, unchanged, rollover, unrelated, malformed };

struct PointerReport {
    int32_t x = 0, y = 0, wheel = 0, pan = 0;
    /// Absolute axes span [0, INT32_MAX]. -1 means absent from this report.
    int32_t absolute_x = -1, absolute_y = -1;
    uint8_t buttons = 0;
};

/// Bounded HID interpreter for keyboard inputs and Mouse collections.
class Keyboard {
public:
    Keyboard() = default;
    Keyboard(const Keyboard&) = delete;
    Keyboard& operator=(const Keyboard&) = delete;
    ~Keyboard();
    bool parse(const uint8_t*, size_t);
    Result report(const uint8_t*, size_t, Keys&);

    bool has_keyboard() const {
        return valid_ && count_;
    }

    bool has_pointer() const {
        return valid_ && pointer_count_;
    }

    Result pointer(const uint8_t*, size_t, PointerReport&);
    void reset();
    size_t leds_size(uint8_t id) const;
    // Return the complete output report size (including a nonzero report ID),
    // or zero when this ID has no safe, supported LED-only output layout.
    size_t leds(uint8_t id, uint8_t mask, uint8_t* output, size_t capacity) const;

private:
    struct Field {
        uint32_t offset = 0;
        uint16_t count = 0, maximum = 0;
        uint8_t bits = 0, id = 0;
        bool variable = false, consumer = false;
        uint16_t first_usage = 0;
        uint32_t usage_count = 0;
        uint16_t* usages = nullptr; // Explicit list; ranges need only first_usage.

        unsigned usage(unsigned index) const {
            return usages ? usages[index] : first_usage + index;
        }
    };

    Field* fields_ = nullptr;
    size_t field_capacity_ = 0;

    struct Led {
        uint32_t offset = 0;
        uint8_t id = 0, usage = 0;
    };

    Led* leds_ = nullptr;
    size_t led_capacity_ = 0;

    unsigned led_count_ = 0;
    uint32_t output_bits_[256]{};
    bool opaque_output_[256]{};
    unsigned count_ = 0;
    uint32_t input_bits_[256]{};
    bool ids_ = false, valid_ = false;
    // IDs are bytes, but only IDs carrying keyboard fields need key snapshots.
    uint8_t state_index_[256]{};
    Keys* states_ = nullptr;
    size_t state_count_ = 0, state_capacity_ = 0;
    Keys combined_{};

    enum class PointerUsage : uint8_t { button, x, y, absolute_x, absolute_y, wheel, pan };

    struct PointerField {
        uint32_t offset;
        int32_t minimum, maximum;
        PointerUsage usage;
        uint8_t bits, id, button;
    };

    PointerField* pointer_ = nullptr;
    size_t pointer_count_ = 0, pointer_capacity_ = 0;
    uint8_t pointer_buttons_[256]{};
};
}
