// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/input/hid/keyboard.hpp"
#include <tunix/internal/hid_geometry.hpp>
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

// Linkr 1d6b:0104 keyboard, read from N100 Linux HID sysfs. Logical
// selectors exceed the usage set; LED bit 3 is a generic indicator.
constexpr uint8_t linkr[]{
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25,
    0x01, 0x75, 0x01, 0x95, 0x03, 0x91, 0x02, 0x09, 0x4b, 0x95, 0x01, 0x91, 0x02, 0x95, 0x04,
    0x91, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x95, 0x08, 0x81, 0x02, 0x75, 0x08, 0x95,
    0x01, 0x81, 0x01, 0x19, 0x00, 0x29, 0x91, 0x26, 0xff, 0x00, 0x95, 0x06, 0x81, 0x00, 0xc0,
};

int main() {
    auto keyboard = std::make_unique<Keyboard>();
    std::vector<uint8_t> many;
    for (unsigned i = 0; i < 40; ++i)
        many.insert(many.end(), {0xa1, 1});
    for (unsigned i = 1; i <= 40; ++i) {
        many.insert(many.end(), {0x85, uint8_t(i)});
        many.insert(many.end(), boot, boot + sizeof(boot));
    }
    many.insert(many.end(), 40, 0xc0);
    assert(keyboard->parse(many.data(), many.size()));
    uint8_t last_led[2]{};
    assert(keyboard->leds(40, 3, last_led, sizeof(last_led)) == 2 && last_led[1] == 3);
    Keys keys;
    uint8_t report[8]{2, 0, 4};
    assert(keyboard->parse(boot, sizeof(boot)));
    tunix::hid::ReportGeometry geometry;
    assert(tunix::hid::report_geometry(boot, sizeof(boot), geometry) && geometry.input == 8 &&
           geometry.output == 1 && geometry.feature == 0);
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
    assert(tunix::hid::report_geometry(ids.data(), ids.size(), geometry) && geometry.input == 9 &&
           geometry.output == 2);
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
    // A long explicit usage list may repeat keys beyond the keyboard bitmap width.
    std::vector<uint8_t> explicit_usages(bitmap, bitmap + sizeof(bitmap) - 7);
    for (unsigned i = 0; i < 300; ++i)
        explicit_usages.insert(explicit_usages.end(), {9, 4});
    explicit_usages.insert(explicit_usages.end(), {0x81, 2, 0xc0});
    assert(keyboard->parse(explicit_usages.data(), explicit_usages.size()));
    // More elements than distinct keys is valid. Only the final element is
    // set, beyond the old 256-element ceiling and beyond the usage range.
    constexpr uint8_t wide[]{5,    7,    0xa1, 1,    0x15, 0,    0x25, 1,    0x75, 1,
                             0x96, 0x2c, 1,    0x19, 4,    0x29, 5,    0x81, 2,    0xc0};
    uint8_t wide_report[38]{};
    wide_report[37] = 8;
    assert(keyboard->parse(wide, sizeof(wide)));
    assert(keyboard->report(wide_report, sizeof(wide_report), keys) == Result::changed &&
           keys.contains(5) && !keys.contains(4));
    // Opaque padding can put a real keyboard or LED field past 65535 bits.
    std::vector<uint8_t> padded{5, 7,    0xa1, 1,    0x76, 0,    1, 0x96, 8,    1,    0x81,
                                1, 0x91, 1,    0x15, 0,    0x25, 1, 0x75, 1,    0x95, 1,
                                9, 4,    0x81, 2,    5,    8,    9, 1,    0x91, 2,    0xc0};
    std::vector<uint8_t> large_report(264 * 32 + 1);
    large_report.back() = 1;
    assert(keyboard->parse(padded.data(), padded.size()));
    assert(tunix::hid::report_geometry(padded.data(), padded.size(), geometry) &&
           geometry.input == large_report.size() && geometry.output == large_report.size());
    assert(keyboard->report(large_report.data(), large_report.size(), keys) == Result::changed &&
           keys.contains(4));
    assert(keyboard->leds(0, 1, large_report.data(), large_report.size()) == large_report.size());
    assert(!large_report[0] && large_report.back() == 1);
    padded[8] = 0;
    padded[9] = 2; // 512 256-bit elements exceed the report-bit budget.
    assert(!keyboard->parse(padded.data(), padded.size()));
    assert(!tunix::hid::report_geometry(padded.data(), padded.size(), geometry) &&
           geometry.input == large_report.size());
    // All 255 numbered keyboard reports can contribute the same key.
    std::vector<uint8_t> all_ids{5, 7, 0xa1, 1, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 1};
    for (unsigned id = 1; id <= 255; ++id)
        all_ids.insert(all_ids.end(), {0x85, uint8_t(id), 9, 4, 0x81, 2});
    all_ids.push_back(0xc0);
    assert(keyboard->parse(all_ids.data(), all_ids.size()));
    uint8_t key_event[]{255, 1};
    assert(keyboard->report(key_event, 2, keys) == Result::changed && keys.contains(4));
    key_event[0] = 1;
    assert(keyboard->report(key_event, 2, keys) == Result::unchanged && keys.contains(4));
    key_event[1] = 0;
    assert(keyboard->report(key_event, 2, keys) == Result::unchanged && keys.contains(4));
    keyboard->reset();
    key_event[0] = 255;
    assert(keyboard->report(key_event, 2, keys) == Result::unchanged && !keys.contains(4));
    // Malformed global stack, long item and oversized field bounds.
    for (auto bad :
         {std::vector<uint8_t>{0xb4}, std::vector<uint8_t>{0xfe, 0, 0},
          std::vector<uint8_t>{0x85, 0}, std::vector<uint8_t>{0xa4, 0xa4, 0xa4, 0xa4, 0xa4}})
        assert(!keyboard->parse(bad.data(), bad.size()));
    assert(keyboard->report(report, 8, keys) == Result::malformed);
    assert(keyboard->parse(linkr, sizeof(linkr)));
    report[2] = 4;
    assert(keyboard->report(report, 8, keys) == Result::changed && keys.contains(4));
    report[2] = 0x92; // Undeclared selectors must never invent keys.
    assert(keyboard->report(report, 8, keys) == Result::malformed);
    assert(keyboard->leds(0, 7, led, sizeof(led)) == 1 && led[0] == 7);
    std::vector<uint8_t> unsafe_led(linkr, linkr + sizeof(linkr));
    unsafe_led[23] = 0x4c; // System Suspend is not a generic status lamp.
    assert(keyboard->parse(unsafe_led.data(), unsafe_led.size()));
    assert(!keyboard->leds(0, 7, led, sizeof(led)));

    // Numbered mouse report with three buttons, padding, relative X/Y and wheel.
    constexpr uint8_t mouse[]{
        0x05, 1,    0x09, 2,    0xa1, 1,    0x85, 9,    0x09, 1,    0xa1, 0,    0x05,
        9,    0x19, 1,    0x29, 3,    0x15, 0,    0x25, 1,    0x75, 1,    0x95, 3,
        0x81, 2,    0x95, 5,    0x81, 1,    0x05, 1,    0x09, 0x30, 0x09, 0x31, 0x09,
        0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 8,    0x95, 3,    0x81, 6,    0xc0, 0xc0,
    };
    // Consumer arrays may span all 16-bit usage IDs. Unrelated selections,
    // including 1..3, release prior keys and never signal keyboard rollover.
    const uint8_t media[] = {0x05, 0x0c, 0x09, 0x01, 0xa1, 1,    0x85, 1,    0x19, 0,    0x2a,
                             0xff, 0xff, 0x15, 0,    0x26, 0xff, 0xff, 0x75, 16,   0x95, 1,
                             0x81, 0,    0x85, 2,    0x09, 0xe2, 0x09, 0xe9, 0x09, 0xea, 0x25,
                             1,    0x75, 1,    0x95, 3,    0x81, 2,    0xc0};
    assert(keyboard->parse(media, sizeof(media)) && keyboard->has_keyboard());
    uint8_t media_arr[] = {1, 0xe9, 0};
    uint8_t media_bits[] = {2, 5};
    assert(keyboard->report(media_arr, 3, keys) == Result::changed && keys.contains(0x80));
    assert(keyboard->report(media_bits, 2, keys) == Result::changed && keys.contains(0x7f) &&
           keys.contains(0x80) && keys.contains(0x81));
    media_arr[1] = 2;
    assert(keyboard->report(media_arr, 3, keys) == Result::changed && !keys.contains(0x80) &&
           !keys.contains(2));
    assert(keyboard->parse(mouse, sizeof(mouse)) && keyboard->has_pointer() &&
           !keyboard->has_keyboard());
    PointerReport pointer;
    uint8_t motion[]{9, 0x05, 0xfc, 0x7f, 0xff};
    assert(keyboard->pointer(motion, sizeof(motion), pointer) == Result::changed &&
           pointer.buttons == 5 && pointer.x == -4 && pointer.y == 127 && pointer.wheel == -1);
    assert(keyboard->pointer(motion, sizeof(motion) - 1, pointer) == Result::malformed);
    motion[2] = 0x80;
    assert(keyboard->pointer(motion, sizeof(motion), pointer) == Result::malformed);
    motion[0] = 8;
    assert(keyboard->pointer(motion, sizeof(motion), pointer) == Result::unrelated);

    // Linkr exposes two Mouse collections. Both declare Consumer AC Pan
    // (usage 0x0238), including when the other axes live on Generic Desktop.
    constexpr uint8_t linkr_relative[]{
        0x05, 1,    0x09, 2,    0xa1, 1,    0x09, 1,    0xa1, 0,    0x05, 9,    0x19,
        1,    0x29, 8,    0x15, 0,    0x25, 1,    0x95, 8,    0x75, 1,    0x81, 2,
        0x05, 1,    0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75,
        8,    0x95, 3,    0x81, 6,    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25,
        0x7f, 0x75, 8,    0x95, 1,    0x81, 6,    0xc0, 0xc0,
    };
    constexpr uint8_t linkr_absolute[]{
        0x05, 1,    0x09, 2,    0xa1, 1,    0x05, 9,    0x19, 1,    0x29, 8,    0x15, 0,
        0x25, 1,    0x95, 8,    0x75, 1,    0x81, 2,    0x05, 1,    0x09, 0x30, 0x09, 0x31,
        0x16, 0,    0,    0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 2,    0x81, 2,    0x09, 0x38,
        0x15, 0x81, 0x25, 0x7f, 0x75, 8,    0x95, 1,    0x81, 6,    0x05, 0x0c, 0x0a, 0x38,
        2,    0x15, 0x81, 0x25, 0x7f, 0x75, 8,    0x95, 1,    0x81, 6,    0xc0,
    };
    assert(keyboard->parse(linkr_relative, sizeof(linkr_relative)) && keyboard->has_pointer());
    const uint8_t relative_report[]{0x80, 0x13, 0xfd, 1, 0xfe};
    assert(keyboard->pointer(relative_report, sizeof(relative_report), pointer) == Result::changed);
    assert(pointer.x == 19 && pointer.y == -3 && pointer.pan == -2 && pointer.wheel == 1 &&
           pointer.absolute_x == -1 && pointer.absolute_y == -1 && pointer.buttons == 0x80);

    assert(keyboard->parse(linkr_absolute, sizeof(linkr_absolute)) && keyboard->has_pointer());
    uint8_t absolute_report[]{1, 0xff, 0x7f, 0, 0, 0xff, 2};
    assert(keyboard->pointer(absolute_report, sizeof(absolute_report), pointer) == Result::changed);
    assert(pointer.absolute_x == INT32_MAX && pointer.absolute_y == 0 && !pointer.x && !pointer.y &&
           pointer.wheel == -1 && pointer.pan == 2 && pointer.buttons == 1);
    absolute_report[2] = 0x80;
    assert(keyboard->pointer(absolute_report, sizeof(absolute_report), pointer) ==
           Result::malformed);
    assert(pointer.absolute_x == INT32_MAX && pointer.buttons == 1);

    // Every one-byte mutation must remain bounded even when it is valid HID.
    for (unsigned i = 0; i < sizeof(boot); ++i)
        for (unsigned value = 0; value < 256; ++value) {
            std::vector<uint8_t> mutation(boot, boot + sizeof(boot));
            mutation[i] = value;
            if (keyboard->parse(mutation.data(), mutation.size()))
                keyboard->report(report, 8, keys);
        }
    puts(
        "PASS: HID keyboard and pointer reports, IDs, signed motion, rollover and malformed bounds");
}
