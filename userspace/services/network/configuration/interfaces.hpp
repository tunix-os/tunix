// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "buffer.hpp"
#include "../internet/routes.hpp"
#include "../ipv6/address.hpp"
#include <arpa/inet.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>

namespace network::configuration {
/** Parsed persistent policy, not live state or authority. Device names must be
 * resolved against an admitted inventory before constructing a transaction.
 * No shell evaluation, include files or environment substitution.
 */
struct Interface {
    char name[16]{};

    struct Address {
        uint32_t address{}; ///< Host-order IPv4 value.
        uint8_t prefix{};
    };

    Buffer<Address> addresses;

    size_t address_count{};
    uint32_t gateway{};
    bool automatic{}, loopback{}, dhcp{};
    bool ipv6{}, autoconf6{}, information6{};

    struct Address6 {
        network::ipv6::Address address;
        uint8_t prefix{};
    };

    Buffer<Address6> addresses6;

    size_t address6_count{};
    network::ipv6::Address gateway6;
};

using Interfaces = Buffer<Interface>;
enum class Error { none, syntax, unsupported, duplicate, address, incomplete, memory };

struct Diagnostic {
    Error error{};
    size_t line{}; ///< One-based source line; zero for a failure before parsing.
};

namespace detail {
struct Word {
    const char* data{};
    size_t size{};

    bool is(const char* text) const {
        size_t i = 0;
        while (i < size && text[i] && data[i] == text[i])
            ++i;
        return i == size && !text[i];
    }
};

inline bool name(Word word) {
    if (!word.size || word.size >= sizeof(Interface::name))
        return false;
    for (size_t i = 0; i < word.size; ++i) {
        const char c = word.data[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

inline bool number(Word word, unsigned limit, unsigned& value) {
    if (!word.size)
        return false;
    unsigned result = 0;
    for (size_t i = 0; i < word.size; ++i) {
        if (word.data[i] < '0' || word.data[i] > '9')
            return false;
        const unsigned digit = unsigned(word.data[i] - '0');
        if (digit > limit || result > (limit - digit) / 10)
            return false;
        result = result * 10 + digit;
    }
    value = result;
    return true;
}

inline bool ipv4(Word word, uint32_t& value) {
    uint32_t result = 0;
    size_t begin = 0;
    for (unsigned part = 0; part < 4; ++part) {
        size_t end = begin;
        while (end < word.size && word.data[end] != '.')
            ++end;
        unsigned byte;
        if (!number({word.data + begin, end - begin}, 255, byte) ||
            (part != 3 ? end == word.size : end != word.size))
            return false;
        result = (result << 8) | byte;
        begin = end + 1;
    }
    value = result;
    return true;
}

inline bool ipv6(Word word, network::ipv6::Address& value) {
    if (!word.size || word.size >= INET6_ADDRSTRLEN)
        return false;
    char text[INET6_ADDRSTRLEN]{};
    for (size_t i = 0; i < word.size; ++i)
        text[i] = word.data[i];
    return inet_pton(AF_INET6, text, value.bytes) == 1 && value.unicast() && !value.loopback();
}

}

/** Parse the complete file before applying any configuration. On error
 * output is untouched; callers can report the failing line without publishing
 * a partial interface set. Repeated address directives add secondary addresses;
 * CIDR prefixes are preferred. A netmask applies to the current address (or the
 * first upcoming address if none has been given). Ordering defines primary.
 */
inline bool parse_interfaces(const char* input, size_t bytes, Interfaces& output,
                             Diagnostic& diagnostic) {
    using detail::Word;
    diagnostic = {};
    auto fail = [&](Error error, size_t line) {
        diagnostic = {error, line};
        return false;
    };
    if (!input && bytes)
        return fail(Error::syntax, 0);
    Interfaces pending{};
    Buffer<Word> automatic, tokens;
    size_t line = 0, position = 0;
    Interface* current = nullptr;
    bool have_address = false, have_prefix = false, have_gateway = false;
    auto complete = [&] {
        if (!current || current->loopback || current->dhcp || current->information6)
            return true;
        if (current->ipv6) {
            if (!current->address6_count)
                return current->autoconf6 && !have_gateway;
            if (!have_prefix)
                return false;
            bool gateway_reachable = !have_gateway || current->gateway6.link_local();
            for (size_t i = 0; i < current->address6_count; ++i) {
                const auto& address = current->addresses6[i];
                if (have_gateway && address.address == current->gateway6)
                    return false;
                gateway_reachable |= current->gateway6.matches(address.address, address.prefix);
            }
            return gateway_reachable;
        }
        if (!have_address || !have_prefix)
            return false;
        bool gateway_reachable = !have_gateway;
        for (size_t n = 0; n < current->address_count; ++n) {
            const auto& address = current->addresses[n];
            if (!internet::physical_unicast(address.address))
                return false;
            const auto mask = internet::prefix_mask(address.prefix);
            const auto host = address.address & ~mask;
            if (address.prefix < 31 && (!host || host == ~mask))
                return false;
            if (have_gateway) {
                const auto gateway_host = current->gateway & ~mask;
                if (!internet::physical_unicast(current->gateway) ||
                    current->gateway == address.address)
                    return false;
                gateway_reachable |=
                    (current->gateway & mask) == (address.address & mask) &&
                    (address.prefix >= 31 || (gateway_host && gateway_host != ~mask));
            }
        }
        if (!gateway_reachable)
            return false;
        return true;
    };
    while (position < bytes) {
        ++line;
        size_t end = position;
        while (end < bytes && input[end] != '\n')
            ++end;
        tokens.count = 0;
        size_t cursor = position;
        while (cursor < end) {
            const char c = input[cursor];
            if (c == '#')
                break;
            if (c == ' ' || c == '\t' || c == '\r') {
                ++cursor;
                continue;
            }
            const auto begin = cursor;
            while (cursor < end && input[cursor] != ' ' && input[cursor] != '\t' &&
                   input[cursor] != '\r' && input[cursor] != '#') {
                if (static_cast<unsigned char>(input[cursor]) < 32 ||
                    static_cast<unsigned char>(input[cursor]) >= 127)
                    return fail(Error::syntax, line);
                ++cursor;
            }
            if (!tokens.append({input + begin, cursor - begin}))
                return fail(Error::memory, line);
        }
        position = end + (end < bytes);
        const auto count = tokens.count;
        const auto* words = tokens.entries;
        if (!count)
            continue;
        if (words[0].is("auto")) {
            if (count < 2)
                return fail(Error::syntax, line);
            for (size_t n = 1; n < count; ++n) {
                if (!detail::name(words[n]))
                    return fail(Error::syntax, line);
                for (size_t i = 0; i < automatic.count; ++i)
                    if (words[n].size == automatic.entries[i].size &&
                        !__builtin_memcmp(words[n].data, automatic.entries[i].data, words[n].size))
                        return fail(Error::duplicate, line);
                if (!automatic.append(words[n]))
                    return fail(Error::memory, line);
            }
            continue;
        }
        if (words[0].is("iface")) {
            if (!complete())
                return fail(Error::incomplete, line);
            if (count != 4 || !detail::name(words[1]))
                return fail(Error::syntax, line);
            const bool six = words[2].is("inet6");
            if ((!six && !words[2].is("inet")) ||
                (!words[3].is("static") && !words[3].is("loopback") && !words[3].is("dhcp") &&
                 !(six && (words[3].is("auto") || words[3].is("dhcp-info")))))
                return fail(Error::unsupported, line);
            for (size_t i = 0; i < pending.count; ++i)
                if (words[1].is(pending.entries[i].name) && pending.entries[i].ipv6 == six)
                    return fail(Error::duplicate, line);
            if (!pending.append({}))
                return fail(Error::memory, line);
            current = &pending.entries[pending.count - 1];
            for (size_t i = 0; i < words[1].size; ++i)
                current->name[i] = words[1].data[i];
            current->ipv6 = six;
            current->autoconf6 = six && words[3].is("auto");
            current->information6 = six && words[3].is("dhcp-info");
            current->loopback = words[3].is("loopback");
            current->dhcp = words[3].is("dhcp");
            if (current->loopback != words[1].is("lo"))
                return fail(Error::unsupported, line);
            if (current->loopback && !six) {
                if (!current->addresses.append({0x7f000001, 8}))
                    return fail(Error::memory, line);
                current->address_count = 1;
            }
            have_address = have_prefix = have_gateway = false;
            continue;
        }
        if (!current || current->loopback || current->dhcp || current->information6 || count != 2)
            return fail(Error::syntax, line);
        if (current->ipv6) {
            if (words[0].is("address")) {
                if (have_address && !have_prefix)
                    return fail(Error::incomplete, line);
                if (have_address)
                    have_prefix = false;
                if (current->address6_count == current->addresses6.count &&
                    !current->addresses6.append({}))
                    return fail(Error::memory, line);
                auto& address = current->addresses6[current->address6_count];
                size_t slash = 0;
                while (slash < words[1].size && words[1].data[slash] != '/')
                    ++slash;
                if (!detail::ipv6({words[1].data, slash}, address.address))
                    return fail(Error::address, line);
                for (size_t i = 0; i < current->address6_count; ++i)
                    if (current->addresses6[i].address == address.address)
                        return fail(Error::duplicate, line);
                if (slash < words[1].size) {
                    unsigned prefix;
                    if (have_prefix ||
                        !detail::number({words[1].data + slash + 1, words[1].size - slash - 1}, 128,
                                        prefix))
                        return fail(Error::address, line);
                    address.prefix = prefix;
                    have_prefix = true;
                }
                ++current->address6_count;
                have_address = true;
            } else if (words[0].is("netmask")) {
                unsigned prefix;
                if (have_prefix || !detail::number(words[1], 128, prefix))
                    return fail(Error::address, line);
                if (!current->addresses6.count && !current->addresses6.append({}))
                    return fail(Error::memory, line);
                current->addresses6[current->address6_count ? current->address6_count - 1 : 0]
                    .prefix = prefix;
                have_prefix = true;
            } else if (words[0].is("gateway")) {
                if (have_gateway || !detail::ipv6(words[1], current->gateway6))
                    return fail(Error::address, line);
                have_gateway = true;
            } else
                return fail(Error::unsupported, line);
            continue;
        }
        if (words[0].is("address")) {
            if (have_address && !have_prefix)
                return fail(Error::incomplete, line);
            if (have_address)
                have_prefix = false;
            if (current->address_count == current->addresses.count &&
                !current->addresses.append({}))
                return fail(Error::memory, line);
            auto& address = current->addresses[current->address_count];
            size_t slash = 0;
            while (slash < words[1].size && words[1].data[slash] != '/')
                ++slash;
            if (!detail::ipv4({words[1].data, slash}, address.address))
                return fail(Error::address, line);
            for (size_t i = 0; i < current->address_count; ++i)
                if (current->addresses[i].address == address.address)
                    return fail(Error::duplicate, line);
            if (slash < words[1].size) {
                unsigned prefix;
                if (have_prefix)
                    return fail(Error::duplicate, line);
                if (!detail::number({words[1].data + slash + 1, words[1].size - slash - 1}, 32,
                                    prefix))
                    return fail(Error::address, line);
                address.prefix = uint8_t(prefix);
                have_prefix = true;
            }
            ++current->address_count;
            have_address = true;
        } else if (words[0].is("netmask")) {
            if (have_prefix)
                return fail(Error::duplicate, line);
            uint32_t mask;
            if (!detail::ipv4(words[1], mask))
                return fail(Error::address, line);
            unsigned prefix = 0;
            while (prefix < 32 && (mask & (uint32_t(1) << (31 - prefix))))
                ++prefix;
            if (mask != internet::prefix_mask(prefix))
                return fail(Error::address, line);
            if (!current->addresses.count && !current->addresses.append({}))
                return fail(Error::memory, line);
            current->addresses[current->address_count ? current->address_count - 1 : 0].prefix =
                uint8_t(prefix);
            have_prefix = true;
        } else if (words[0].is("gateway")) {
            if (have_gateway)
                return fail(Error::duplicate, line);
            if (!detail::ipv4(words[1], current->gateway))
                return fail(Error::address, line);
            have_gateway = true;
        } else
            return fail(Error::unsupported, line);
    }
    if (!complete())
        return fail(Error::incomplete, line);
    for (size_t n = 0; n < automatic.count; ++n) {
        bool found = false;
        for (size_t i = 0; i < pending.count; ++i) {
            if (automatic.entries[n].is(pending.entries[i].name)) {
                pending.entries[i].automatic = true;
                found = true;
            }
        }
        if (!found)
            return fail(Error::incomplete, line);
    }
    output = static_cast<Interfaces&&>(pending);
    return true;
}

/** Read and validate a complete policy. An empty diagnostic denotes an I/O
 * failure, with errno describing the underlying error. */
inline bool read_interfaces(const char* path, Interfaces& output, Diagnostic& diagnostic) {
    diagnostic = {};
    FILE* file = fopen(path, "r");
    if (!file)
        return false;
    Buffer<char> input;
    constexpr size_t chunk = 4096;
    int error = 0;
    for (;;) {
        if (input.count > SIZE_MAX - chunk || !input.reserve(input.count + chunk)) {
            error = ENOMEM;
            break;
        }
        const auto bytes = fread(input.entries + input.count, 1, chunk, file);
        input.count += bytes;
        if (bytes != chunk) {
            if (ferror(file))
                error = errno ? errno : EIO;
            break;
        }
    }
    fclose(file);
    if (error) {
        errno = error;
        return false;
    }
    if (!parse_interfaces(input.entries, input.count, output, diagnostic)) {
        errno = diagnostic.error == Error::memory ? ENOMEM : EINVAL;
        return false;
    }
    return true;
}

}
