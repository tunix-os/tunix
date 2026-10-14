#pragma once
#include <stdint.h>

namespace kernel::keyboard {
// Scan-code set 2 with controller translation disabled. Pure state machine:
// independent of ports/IRQs, so malformed sequences can be tested on the host.
class Decoder {
public:
    void reset() {
        *this = {};
    }

    int feed(uint8_t code) {
        if (pause_) {
            --pause_;
            return -1;
        }
        if (code == 0xe1) {
            pause_ = 7;
            extended_ = released_ = false;
            return -1;
        }
        if (code == 0xe0) {
            extended_ = true;
            return -1;
        }
        if (code == 0xf0) {
            released_ = true;
            return -1;
        }
        const bool extended = extended_, released = released_;
        extended_ = released_ = false;
        if (!extended && (code == 0x12 || code == 0x59)) {
            (code == 0x12 ? left_shift_ : right_shift_) = !released;
            return -1;
        }
        if (code == 0x14) {
            (extended ? right_ctrl_ : left_ctrl_) = !released;
            return -1;
        }
        if (!extended && code == 0x58) {
            if (!released && !caps_down_)
                caps_ = !caps_;
            caps_down_ = !released;
            return -1;
        }
        if (released)
            return -1;
        if (extended)
            return code == 0x5a ? '\r' : code == 0x4a ? '/' : -1;

        struct Key {
            uint8_t code;
            char plain, shifted;
        };

        static constexpr Key keys[] = {
            {0x1c, 'a', 'A'},   {0x32, 'b', 'B'},  {0x21, 'c', 'C'},   {0x23, 'd', 'D'},
            {0x24, 'e', 'E'},   {0x2b, 'f', 'F'},  {0x34, 'g', 'G'},   {0x33, 'h', 'H'},
            {0x43, 'i', 'I'},   {0x3b, 'j', 'J'},  {0x42, 'k', 'K'},   {0x4b, 'l', 'L'},
            {0x3a, 'm', 'M'},   {0x31, 'n', 'N'},  {0x44, 'o', 'O'},   {0x4d, 'p', 'P'},
            {0x15, 'q', 'Q'},   {0x2d, 'r', 'R'},  {0x1b, 's', 'S'},   {0x2c, 't', 'T'},
            {0x3c, 'u', 'U'},   {0x2a, 'v', 'V'},  {0x1d, 'w', 'W'},   {0x22, 'x', 'X'},
            {0x35, 'y', 'Y'},   {0x1a, 'z', 'Z'},  {0x16, '1', '!'},   {0x1e, '2', '@'},
            {0x26, '3', '#'},   {0x25, '4', '$'},  {0x2e, '5', '%'},   {0x36, '6', '^'},
            {0x3d, '7', '&'},   {0x3e, '8', '*'},  {0x46, '9', '('},   {0x45, '0', ')'},
            {0x0e, '`', '~'},   {0x4e, '-', '_'},  {0x55, '=', '+'},   {0x54, '[', '{'},
            {0x5b, ']', '}'},   {0x5d, '\\', '|'}, {0x4c, ';', ':'},   {0x52, '\'', '"'},
            {0x41, ',', '<'},   {0x49, '.', '>'},  {0x4a, '/', '?'},   {0x29, ' ', ' '},
            {0x5a, '\r', '\r'}, {0x66, 127, 127},  {0x0d, '\t', '\t'}, {0x76, 27, 27}};
        for (const auto& key : keys) {
            if (key.code != code)
                continue;
            const bool letter = key.plain >= 'a' && key.plain <= 'z';
            const bool shifted = (left_shift_ || right_shift_) != (letter && caps_);
            char value = shifted ? key.shifted : key.plain;
            if (left_ctrl_ || right_ctrl_) {
                if (key.plain == ' ')
                    value = 0;
                else if (letter)
                    value = char(key.plain - 'a' + 1);
                else if (value >= '@' && value <= '_')
                    value &= 31;
            }
            return uint8_t(value);
        }
        return -1;
    }

private:
    bool extended_ = false, released_ = false;
    bool left_shift_ = false, right_shift_ = false, left_ctrl_ = false, right_ctrl_ = false;
    bool caps_ = false, caps_down_ = false;
    unsigned pause_ = 0;
};
}
