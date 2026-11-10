/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2004 by Internet Systems Consortium, Inc. ("ISC")
 * Copyright (c) 1996,1999 by Internet Software Consortium.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT
 * OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace network::resolver {
/** Canonical uncompressed DNS name, including the final root octet.
 * Label boundaries are retained: a literal dot/NUL inside a wire label cannot
 * become a separator/terminator. Fold ASCII only; IDNA presentation is separate.
 * Adapted from FreeBSD ns_name_unpack2/ns_name_ntol, with value publication on
 * success and an explicit compression-hop bound. See DNS-PORT.md for provenance.
 */
class Name {
    uint8_t bytes_[255]{};
    unsigned size_ = 1;

    static uint8_t lower(uint8_t c) {
        return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    }

public:
    const uint8_t* data() const {
        return bytes_;
    }

    unsigned size() const {
        return size_;
    }

    bool root() const {
        return size_ == 1;
    }

    bool operator==(const Name& other) const {
        return size_ == other.size_ && !memcmp(bytes_, other.bytes_, size_);
    }

    bool operator!=(const Name& other) const {
        return !(*this == other);
    }

    /// Label-aware suffix test: example. encloses a.example., never notexample.
    bool encloses(const Name& child) const {
        if (size_ > child.size_)
            return false;
        const unsigned suffix = child.size_ - size_;
        unsigned at = 0;
        while (at < suffix) {
            const auto count = child.bytes_[at];
            if (!count)
                return false;
            at += count + 1;
        }
        return at == suffix && !memcmp(bytes_, child.bytes_ + at, size_);
    }

    /** Parse a host-style ASCII presentation, allowing one trailing dot.
     * No locale conversion, escaped labels, Unicode conversion or search suffixes.
     * The caller supplies an explicit extent; embedded NUL is never accepted.
     */
    static bool parse(const char* text, size_t length, Name& result) {
        if (!text || !length || length > 254)
            return false;
        Name prepared;
        if (length == 1 && text[0] == '.') {
            result = prepared;
            return true;
        }
        if (text[length - 1] == '.')
            --length;
        if (!length)
            return false;
        unsigned out = 0;
        size_t at = 0;
        while (at < length) {
            const auto begin = at;
            while (at < length && text[at] != '.')
                ++at;
            const auto count = at - begin;
            if (!count || count > 63 || out + count + 2 > sizeof(prepared.bytes_))
                return false;
            prepared.bytes_[out++] = uint8_t(count);
            for (size_t i = begin; i < at; ++i) {
                const auto c = uint8_t(text[i]);
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '-' || c == '_'))
                    return false;
                prepared.bytes_[out++] = lower(c);
            }
            if (at < length && ++at == length)
                return false;
        }
        prepared.bytes_[out++] = 0;
        prepared.size_ = out;
        result = prepared;
        return true;
    }

    /** Unpack at offset and advance only over the original encoded extent.
     * Pointers may refer anywhere within the packet; checked traversal and a
     * 128-hop ceiling reject cycles/pathological chains. Never retain pointers
     * into the input in the resulting name. Extended label types are unsupported.
     */
    static bool decode(const uint8_t* packet, size_t length, size_t& offset, Name& result) {
        if (!packet || offset >= length || length > 65535)
            return false;
        Name prepared;
        size_t at = offset, consumed = 0, checked = 0;
        unsigned out = 0, hops = 0;
        bool jumped = false;
        for (;;) {
            if (at >= length)
                return false;
            const auto count = packet[at++];
            if ((count & 0xc0) == 0xc0) {
                if (at >= length || ++hops > 128)
                    return false;
                if (!jumped)
                    consumed = at + 1 - offset;
                at = (size_t(count & 0x3f) << 8) | packet[at];
                jumped = true;
                checked += 2;
                if (at >= length || checked >= length)
                    return false;
                continue;
            }
            if (count & 0xc0)
                return false;
            if (!count) {
                if (out == sizeof(prepared.bytes_))
                    return false;
                prepared.bytes_[out++] = 0;
                prepared.size_ = out;
                if (!jumped)
                    consumed = at - offset;
                offset += consumed;
                result = prepared;
                return true;
            }
            if (count > length - at || out + count + 2 > sizeof(prepared.bytes_))
                return false;
            prepared.bytes_[out++] = count;
            for (unsigned i = 0; i < count; ++i)
                prepared.bytes_[out++] = lower(packet[at++]);
            checked += count + 1;
            if (checked > length)
                return false;
        }
    }
};
}
