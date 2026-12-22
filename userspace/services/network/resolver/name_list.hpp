// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "name.hpp"

namespace network::resolver {
enum class NameList { okay, malformed, capacity };

/** Uncompressed domain-search names used by DHCPv6 and RA DNSSL. Each accepted
 * name is a private value. Optional all-zero trailing padding is specific to
 * ND's eight-byte option units; it is never accepted in DHCPv6's TLV payload. */
template <class Add> NameList name_list(const uint8_t* bytes, size_t size, bool padding, Add add) {
    if (!bytes || !size)
        return NameList::malformed;
    size_t at = 0;
    unsigned count = 0;
    while (at < size) {
        if (!bytes[at]) {
            if (!padding || !count)
                return NameList::malformed;
            for (; at < size; ++at)
                if (bytes[at])
                    return NameList::malformed;
            break;
        }
        size_t end = at;
        bool terminated = false;
        while (end < size) {
            const unsigned label = bytes[end++];
            if (label > 63 || label > size - end)
                return NameList::malformed;
            if (!label) {
                terminated = true;
                break;
            }
            end += label;
        }
        if (!terminated || end - at > 255)
            return NameList::malformed;
        size_t offset = 0;
        Name name;
        if (!Name::decode(bytes + at, end - at, offset, name) || name.root())
            return NameList::malformed;
        if (!add(name))
            return NameList::capacity;
        ++count;
        at = end;
    }
    return count ? NameList::okay : NameList::malformed;
}
}
