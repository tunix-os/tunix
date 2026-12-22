// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tunix::dns {
/** A final unescaped dot is an explicit absolute-name request. An escaped dot
 * belongs to a label and must not accidentally disable configured searching.
 */
inline bool absolute(const char* text, size_t length) {
    if (!text || !length || text[length - 1] != '.')
        return false;
    unsigned escapes = 0;
    for (size_t at = length - 1; at && text[at - 1] == '\\'; --at)
        ++escapes;
    return !(escapes & 1);
}

/** DNS presentation/wire conversion shared by libc and native tools. This is
 * syntax only, never policy or authority. No IDNA/locale conversion. Escaped
 * octets preserve opaque label boundaries; expanded wire names cap at 255 bytes.
 */
inline bool encode(const char* text, uint8_t (&wire)[256], uint32_t& bytes) {
    if (!text || !*text)
        return false;
    unsigned out = 1, label = 0, count = 0;
    if (text[0] == '.' && !text[1]) {
        wire[0] = 0;
        bytes = 1;
        return true;
    }
    for (size_t at = 0;;) {
        unsigned c = uint8_t(text[at++]);
        if (!c || c == '.') {
            if (!count)
                return false;
            wire[label] = uint8_t(count);
            if (!c || !text[at])
                break;
            if (out >= 254)
                return false;
            label = out++;
            count = 0;
            continue;
        }
        if (c == '\\') {
            c = uint8_t(text[at++]);
            if (!c)
                return false;
            if (c >= '0' && c <= '9') {
                if (text[at] < '0' || text[at] > '9' || !text[at + 1] || text[at + 1] < '0' ||
                    text[at + 1] > '9')
                    return false;
                c = (c - '0') * 100 + unsigned(text[at] - '0') * 10 + unsigned(text[at + 1] - '0');
                at += 2;
                if (c > 255)
                    return false;
            }
        } else if (c <= 32 || c >= 127)
            return false;
        if (++count > 63 || out >= 254)
            return false;
        wire[out++] = uint8_t(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    wire[out++] = 0;
    bytes = out;
    return true;
}

/** Render uncompressed labels, escaping bytes that could alter textual identity.
 * Output capacity includes NUL; failure never promises a usable partial string.
 */
inline bool decode(const uint8_t* wire, size_t bytes, char* text, size_t capacity) {
    if (!wire || !bytes || bytes > 255 || !text || !capacity)
        return false;
    size_t at = 0, out = 0;
    while (at < bytes) {
        const unsigned count = wire[at++];
        if (!count) {
            if (at != bytes)
                return false;
            if (!out) {
                if (capacity < 2)
                    return false;
                text[out++] = '.';
            }
            text[out] = 0;
            return true;
        }
        if (count > 63 || count > bytes - at)
            return false;
        if (out) {
            if (out + 1 >= capacity)
                return false;
            text[out++] = '.';
        }
        for (unsigned i = 0; i < count; ++i) {
            unsigned c = wire[at++];
            const bool escape = c <= 32 || c >= 127 || c == '.' || c == '\\';
            if (out + (escape ? 4 : 1) >= capacity)
                return false;
            if (escape) {
                text[out++] = '\\';
                text[out++] = char('0' + c / 100);
                text[out++] = char('0' + c / 10 % 10);
                text[out++] = char('0' + c % 10);
            } else
                text[out++] = char(c);
        }
    }
    return false;
}
}
