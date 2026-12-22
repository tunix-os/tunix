// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::keyboard {
// Set-2 transport decoding only: layout, locks and repeat belong to userspace.
// The snapshot uses the HID boot-keyboard model so PS/2 and USB share one seat.
class KeyState {
public:
    void reset() {
        *this = {};
    }

    bool feed(uint8_t code) {
        if (pause_) {
            --pause_;
            return false;
        }
        if (code == 0xe1) {
            pause_ = 7;
            extended_ = released_ = false;
            return false;
        }
        if (code == 0xe0) {
            extended_ = true;
            return false;
        }
        if (code == 0xf0) {
            released_ = true;
            return false;
        }
        const bool extended = extended_, released = released_;
        extended_ = released_ = false;
        unsigned usage = 0;
        if (extended) {
            switch (code) {
            case 0x7c:
                // Print Screen may be wrapped in synthetic E0 12 Shift
                // transitions. Ignore those, preserving real modifier state.
                usage = 70;
                break;
            case 0x14:
                usage = 0xe4;
                break;
            case 0x11:
                usage = 0xe6;
                break;
            case 0x1f:
                usage = 0xe3;
                break;
            case 0x27:
                usage = 0xe7;
                break;
            case 0x75:
                usage = 82;
                break;
            case 0x72:
                usage = 81;
                break;
            case 0x6b:
                usage = 80;
                break;
            case 0x74:
                usage = 79;
                break;
            case 0x70:
                usage = 73;
                break;
            case 0x71:
                usage = 76;
                break;
            case 0x6c:
                usage = 74;
                break;
            case 0x69:
                usage = 77;
                break;
            case 0x7d:
                usage = 75;
                break;
            case 0x7a:
                usage = 78;
                break;
            case 0x5a:
                usage = 88;
                break;
            case 0x4a:
                usage = 84;
                break;
            default:
                return false;
            }
        } else {
            static constexpr uint8_t codes[]{
                0x1c, 0x32, 0x21, 0x23, 0x24, 0x2b, 0x34, 0x33, 0x43, 0x3b, 0x42, 0x4b, 0x3a, 0x31,
                0x44, 0x4d, 0x15, 0x2d, 0x1b, 0x2c, 0x3c, 0x2a, 0x1d, 0x22, 0x35, 0x1a, 0x16, 0x1e,
                0x26, 0x25, 0x2e, 0x36, 0x3d, 0x3e, 0x46, 0x45, 0x5a, 0x76, 0x66, 0x0d, 0x29, 0x4e,
                0x55, 0x54, 0x5b, 0x5d, 0, 0x4c, 0x52, 0x0e, 0x41, 0x49, 0x4a, 0x58,
                // F1..F12 retain HID usages 58..69. VT policy stays in input-srv.
                0x05, 0x06, 0x04, 0x0c, 0x03, 0x0b, 0x83, 0x0a, 0x01, 0x09, 0x78, 0x07,
                0x84}; // SysRq (Alt + Print Screen)
            for (unsigned i = 0; i < sizeof(codes); ++i)
                if (codes[i] && codes[i] == code) {
                    usage = i + 4;
                    break;
                }
            if (!usage)
                switch (code) {
                case 0x14:
                    usage = 0xe0;
                    break;
                case 0x12:
                    usage = 0xe1;
                    break;
                case 0x11:
                    usage = 0xe2;
                    break;
                case 0x59:
                    usage = 0xe5;
                    break;
                case 0x77:
                    usage = 83;
                    break;
                case 0x7e:
                    usage = 71;
                    break;
                case 0x69:
                    usage = 89;
                    break;
                case 0x72:
                    usage = 90;
                    break;
                case 0x7a:
                    usage = 91;
                    break;
                case 0x6b:
                    usage = 92;
                    break;
                case 0x73:
                    usage = 93;
                    break;
                case 0x74:
                    usage = 94;
                    break;
                case 0x6c:
                    usage = 95;
                    break;
                case 0x75:
                    usage = 96;
                    break;
                case 0x7d:
                    usage = 97;
                    break;
                case 0x70:
                    usage = 98;
                    break;
                case 0x71:
                    usage = 99;
                    break;
                case 0x79:
                    usage = 87;
                    break;
                case 0x7b:
                    usage = 86;
                    break;
                case 0x7c:
                    usage = 85;
                    break;
                default:
                    return false;
                }
        }
        const uint64_t mask = 1ull << (usage % 64);
        const bool was = words_[usage / 64] & mask;
        if (released)
            words_[usage / 64] &= ~mask;
        else
            words_[usage / 64] |= mask;
        return was != !released;
    }

    void report(uint8_t (&bytes)[8]) const {
        for (auto& byte : bytes)
            byte = 0;
        for (unsigned i = 0; i < 8; ++i)
            if (words_[3] & (1ull << (32 + i)))
                bytes[0] |= 1u << i;
        unsigned count = 0;
        for (unsigned usage = 4; usage < 224; ++usage)
            if (words_[usage / 64] & (1ull << (usage % 64))) {
                if (count == 6) {
                    for (unsigned i = 2; i < 8; ++i)
                        bytes[i] = 1;
                    return;
                }
                bytes[2 + count++] = usage;
            }
    }

private:
    uint64_t words_[4]{};
    bool extended_ = false, released_ = false;
    unsigned pause_ = 0;
};
}
