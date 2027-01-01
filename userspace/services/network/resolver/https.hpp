// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace network::resolver {
/** RFC 8484 POST endpoints. Both peers check the same unambiguous subset.
 * The separate numeric socket address selects the port. The URL supplies
 * the authenticated host and request path, never a second bootstrap route.
 * Length includes the terminating NUL. Returns zero on malformed input.
 */
inline size_t https_host_length(const uint8_t* url, size_t size) {
    constexpr size_t prefix = sizeof("https://") - 1;
    if (!url || size <= prefix + 2 || memcmp(url, "https://", prefix) || url[size - 1])
        return 0;
    size_t end = prefix;
    unsigned label = 0;
    bool alphabetic = false;
    for (; end < size - 1 && url[end] != '/'; ++end) {
        const auto c = url[end];
        if (c == '.') {
            if (!label || url[end - 1] == '-')
                return 0;
            label = 0;
            continue;
        }
        const bool letter = ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z');
        if (!letter && !(c >= '0' && c <= '9') && !(c == '-' && label))
            return 0;
        alphabetic |= letter;
        if (++label > 63)
            return 0;
    }
    if (!alphabetic || !label || url[end - 1] == '-' || end - prefix > 253 || end == size - 1)
        return 0;
    for (size_t i = end; i < size - 1; ++i)
        if (url[i] < 0x21 || url[i] > 0x7e || url[i] == '#' || url[i] == '\\')
            return 0;
    return end - prefix;
}
} // namespace network::resolver
