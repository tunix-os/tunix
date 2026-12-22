// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <arpa/inet.h>
#include <string.h>

namespace {
int digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool ipv4(const char* text, uint8_t out[4]) {
    for (unsigned part = 0; part < 4; ++part) {
        unsigned value = 0, count = 0;
        const char* begin = text;
        while (*text >= '0' && *text <= '9') {
            if (++count > 3)
                return false;
            value = value * 10 + unsigned(*text++ - '0');
        }
        if (!count || value > 255 || (count > 1 && *begin == '0'))
            return false;
        out[part] = uint8_t(value);
        if (part == 3)
            return !*text;
        if (*text++ != '.')
            return false;
    }
    return false;
}

bool ipv6(const char* text, uint8_t out[16]) {
    uint8_t scratch[16]{};
    unsigned used = 0;
    int gap = -1;
    if (*text == ':') {
        if (text[1] != ':')
            return false;
        text += 2;
        gap = 0;
        if (!*text) {
            memcpy(out, scratch, 16);
            return true;
        }
    }
    while (*text) {
        if (used >= 16)
            return false;
        const char* begin = text;
        unsigned value = 0, count = 0;
        while (digit(*text) >= 0) {
            if (++count > 4)
                return false;
            value = (value << 4) | unsigned(digit(*text++));
        }
        if (*text == '.') {
            if (used > 12 || !ipv4(begin, scratch + used))
                return false;
            used += 4;
            text += strlen(text);
            break;
        }
        if (!count)
            return false;
        scratch[used++] = uint8_t(value >> 8);
        scratch[used++] = uint8_t(value);
        if (!*text)
            break;
        if (*text++ != ':')
            return false;
        if (*text == ':') {
            if (gap >= 0)
                return false;
            gap = int(used);
            ++text;
            if (!*text)
                break;
        } else if (!*text)
            return false;
    }
    if (gap >= 0) {
        if (used >= 16)
            return false; // :: must abbreviate at least one word.
        const auto tail = used - unsigned(gap);
        memmove(scratch + 16 - tail, scratch + gap, tail);
        memset(scratch + gap, 0, 16 - used);
    } else if (used != 16)
        return false;
    memcpy(out, scratch, 16);
    return true;
}

char* decimal(char* out, unsigned value) {
    char reverse[10];
    unsigned count = 0;
    do {
        reverse[count++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *out++ = reverse[--count];
    return out;
}

char* format4(char* out, const uint8_t* address) {
    for (unsigned i = 0; i < 4; ++i) {
        if (i)
            *out++ = '.';
        out = decimal(out, address[i]);
    }
    return out;
}
}

extern "C" {
const in6_addr in6addr_any = IN6ADDR_ANY_INIT;
const in6_addr in6addr_loopback = IN6ADDR_LOOPBACK_INIT;

uint16_t htons(uint16_t value) {
    return __builtin_bswap16(value);
}

uint16_t ntohs(uint16_t value) {
    return __builtin_bswap16(value);
}

uint32_t htonl(uint32_t value) {
    return __builtin_bswap32(value);
}

uint32_t ntohl(uint32_t value) {
    return __builtin_bswap32(value);
}

int inet_pton(int family, const char* text, void* destination) {
    uint8_t temporary[16];
    if (family != AF_INET && family != AF_INET6) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (!(family == AF_INET ? ipv4(text, temporary) : ipv6(text, temporary)))
        return 0;
    memcpy(destination, temporary, family == AF_INET ? 4 : 16);
    return 1;
}

const char* inet_ntop(int family, const void* source, char* destination, socklen_t capacity) {
    if (family != AF_INET && family != AF_INET6) {
        errno = EAFNOSUPPORT;
        return nullptr;
    }
    const auto* address = static_cast<const uint8_t*>(source);
    char temporary[INET6_ADDRSTRLEN];
    char* cursor = temporary;
    if (family == AF_INET)
        cursor = format4(cursor, address);
    else {
        in6_addr value;
        memcpy(&value, address, 16);
        if (IN6_IS_ADDR_V4MAPPED(&value)) {
            memcpy(cursor, "::ffff:", 7);
            cursor = format4(cursor + 7, address + 12);
        } else {
            uint16_t words[8];
            for (unsigned i = 0; i < 8; ++i)
                words[i] = uint16_t(unsigned(address[2 * i]) << 8 | address[2 * i + 1]);
            unsigned best = 8, length = 0;
            for (unsigned i = 0; i < 8;) {
                if (words[i]) {
                    ++i;
                    continue;
                }
                const auto begin = i;
                while (i < 8 && !words[i])
                    ++i;
                if (i - begin > length) {
                    best = begin;
                    length = i - begin;
                }
            }
            if (length < 2)
                best = 8;
            for (unsigned i = 0; i < 8;) {
                if (i == best) {
                    *cursor++ = ':';
                    *cursor++ = ':';
                    i += length;
                    continue;
                }
                if (cursor != temporary && cursor[-1] != ':')
                    *cursor++ = ':';
                const auto word = words[i++];
                bool started = false;
                for (int shift = 12; shift >= 0; shift -= 4) {
                    const auto nibble = (word >> shift) & 15;
                    if (nibble || started || !shift) {
                        *cursor++ = "0123456789abcdef"[nibble];
                        started = true;
                    }
                }
            }
        }
    }
    *cursor = 0;
    const size_t size = size_t(cursor - temporary) + 1;
    if (size > capacity) {
        errno = ENOSPC;
        return nullptr;
    }
    memcpy(destination, temporary, size);
    return destination;
}

int inet_aton(const char* text, in_addr* destination) {
    uint32_t parts[4];
    unsigned count = 0;
    for (;;) {
        if (count == 4 || *text < '0' || *text > '9')
            return 0;
        unsigned base = 10;
        uint64_t value = 0;
        if (*text == '0') {
            base = 8;
            ++text;
            if (*text == 'x' || *text == 'X') {
                base = 16;
                ++text;
                if (digit(*text) < 0)
                    return 0;
            }
        }
        while (digit(*text) >= 0 && unsigned(digit(*text)) < base) {
            value = value * base + unsigned(digit(*text++));
            if (value > UINT32_MAX)
                return 0;
        }
        parts[count++] = uint32_t(value);
        if (*text != '.')
            break;
        ++text;
    }
    while (*text == ' ' || (*text >= '\t' && *text <= '\r'))
        ++text;
    if (*text)
        return 0;
    uint32_t value = 0;
    for (unsigned i = 0; i + 1 < count; ++i) {
        if (parts[i] > 255)
            return 0;
        value |= parts[i] << (24 - i * 8);
    }
    const uint64_t maximum = (uint64_t(1) << (8 * (5 - count))) - 1;
    if (parts[count - 1] > maximum)
        return 0;
    value |= parts[count - 1];
    destination->s_addr = htonl(value);
    return 1;
}

in_addr_t inet_addr(const char* text) {
    in_addr address;
    return inet_aton(text, &address) ? address.s_addr : INADDR_NONE;
}

char* inet_ntoa(in_addr address) {
    static thread_local char buffer[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &address, buffer, sizeof(buffer));
    return buffer;
}
}
