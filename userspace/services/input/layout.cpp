// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "layout.hpp"
#include <tunix/input_ring.h>

namespace input {
void Layout::reset() {
    keys_ = {};
    repeat_ = 0;
    next_ = 0;
}

int Layout::console_action(unsigned key) const {
    if (!switch_console || !(keys_.contains(0xe2) || keys_.contains(0xe6)))
        return -1;
    if (key >= 58 && key <= 69)
        return int(key - 58); // HID Keyboard F1 through F12.
    if (key == 79)
        return TU_INPUT_VT_NEXT;
    if (key == 80)
        return TU_INPUT_VT_PREVIOUS;
    return -1;
}

bool Layout::emit(unsigned key, Emit output, void* context) {
    const bool shift = keys_.contains(0xe1) || keys_.contains(0xe5);
    const bool control = keys_.contains(0xe0) || keys_.contains(0xe4);
    const bool alt = keys_.contains(0xe2) || keys_.contains(0xe6);
    if (const int action = console_action(key); action >= 0)
        return switch_console(context, unsigned(action));
    uint8_t data[8];
    unsigned size = 0;
    if (alt)
        data[size++] = 27;
    int character = -1;
    if (key >= 4 && key <= 29) {
        character = control ? key - 3 : ((shift != bool(locks_ & 2)) ? 'A' : 'a') + key - 4;
    } else if (key >= 30 && key <= 39) {
        character = (shift ? "!@#$%^&*()" : "1234567890")[key - 30];
    } else {
        switch (key) {
        case 40:
        case 88:
            character = '\r';
            break;
        case 41:
            character = 27;
            break;
        case 42:
            character = 127;
            break;
        case 43:
            character = '\t';
            break;
        case 44:
            character = control ? 0 : ' ';
            break;
        case 45:
            character = shift ? '_' : '-';
            break;
        case 46:
            character = shift ? '+' : '=';
            break;
        case 47:
            character = shift ? '{' : '[';
            break;
        case 48:
            character = shift ? '}' : ']';
            break;
        case 49:
        case 50:
            character = shift ? '|' : '\\';
            break;
        case 51:
            character = shift ? ':' : ';';
            break;
        case 52:
            character = shift ? '"' : '\'';
            break;
        case 53:
            character = shift ? '~' : '`';
            break;
        case 54:
            character = shift ? '<' : ',';
            break;
        case 55:
            character = shift ? '>' : '.';
            break;
        case 56:
            character = shift ? '?' : '/';
            break;
        case 84:
            character = '/';
            break;
        case 85:
            character = '*';
            break;
        case 86:
            character = '-';
            break;
        case 87:
            character = '+';
            break;
        default:
            break;
        }
    }
    if (key >= 89 && key <= 99 && (locks_ & 1))
        character = "1234567890."[key - 89];
    if (control && character >= '@' && character <= '_')
        character &= 31;
    if (character >= 0)
        data[size++] = character;
    else {
        const char* sequence = nullptr;
        switch (key) {
        case 58:
            sequence = "\033OP";
            break;
        case 59:
            sequence = "\033OQ";
            break;
        case 60:
            sequence = "\033OR";
            break;
        case 61:
            sequence = "\033OS";
            break;
        case 62:
            sequence = "\033[15~";
            break;
        case 63:
            sequence = "\033[17~";
            break;
        case 64:
            sequence = "\033[18~";
            break;
        case 65:
            sequence = "\033[19~";
            break;
        case 66:
            sequence = "\033[20~";
            break;
        case 67:
            sequence = "\033[21~";
            break;
        case 68:
            sequence = "\033[23~";
            break;
        case 69:
            sequence = "\033[24~";
            break;
        case 79:
            sequence = "\033[C";
            break;
        case 80:
            sequence = "\033[D";
            break;
        case 81:
            sequence = "\033[B";
            break;
        case 82:
            sequence = "\033[A";
            break;
        case 73:
            sequence = "\033[2~";
            break;
        case 74:
            sequence = "\033[H";
            break;
        case 75:
            sequence = "\033[5~";
            break;
        case 76:
            sequence = "\033[3~";
            break;
        case 77:
            sequence = "\033[F";
            break;
        case 78:
            sequence = "\033[6~";
            break;
        default:
            return true;
        }
        while (*sequence)
            data[size++] = *sequence++;
    }
    return output(context, data, size);
}

bool Layout::update(const hid::Keys& keys, uint64_t now, Emit output, void* context) {
    const auto previous = keys_;
    keys_ = keys;
    if (repeat_ && !keys_.contains(repeat_))
        repeat_ = 0;
    // Apply lock transitions before printable keys from the same snapshot.
    for (unsigned usage = 0; usage < 256; ++usage)
        if ((usage == 57 || usage == 71 || usage == 83) && keys.contains(usage) &&
            !previous.contains(usage))
            locks_ ^= usage == 57 ? 2 : usage == 71 ? 4 : 1;
    for (unsigned usage = 4; usage < 224; ++usage) {
        if (!keys.contains(usage) || previous.contains(usage) || usage == 57 || usage == 71 ||
            usage == 83)
            continue;
        if (!emit(usage, output, context)) {
            reset();
            return false;
        }
        repeat_ = console_action(usage) < 0 ? usage : 0;
        next_ = now + 500000000;
    }
    return true;
}

bool Layout::tick(uint64_t now, Emit output, void* context) {
    if (!repeat_ || now < next_)
        return true;
    // Adding Alt to an already held arrow does not auto-cycle login consoles.
    if (console_action(repeat_) >= 0) {
        repeat_ = 0;
        return true;
    }
    // Never replay a backlog after scheduling delay or service suspension.
    next_ = now + 33000000;
    return emit(repeat_, output, context);
}
}
