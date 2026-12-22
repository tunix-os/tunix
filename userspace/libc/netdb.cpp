// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <netdb.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/network_context.h>
#include "netdb_lookup.hpp"

namespace {
constexpr int ai_known = AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV | AI_V4MAPPED |
                         AI_ALL | AI_ADDRCONFIG;
constexpr int ni_known = NI_NUMERICHOST | NI_NUMERICSERV | NI_NOFQDN | NI_NAMEREQD | NI_DGRAM;

struct Result {
    addrinfo info{}; // First field: freeaddrinfo releases exactly this allocation.
    sockaddr_storage address{};
};

using netdb::Address;

bool number(const char* text, uint32_t maximum, uint32_t& value) {
    if (!*text)
        return false;
    value = 0;
    do {
        if (*text < '0' || *text > '9')
            return false;
        const auto digit = unsigned(*text++ - '0');
        if (value > (maximum - digit) / 10)
            return false;
        value = value * 10 + digit;
    } while (*text);
    return true;
}

char* decimal(char* output, uint32_t value) {
    char reverse[10];
    unsigned size = 0;
    do {
        reverse[size++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (size)
        *output++ = reverse[--size];
    *output = 0;
    return output;
}

int parse(const char* node, Address& address) {
    if (inet_pton(AF_INET, node, address.bytes) == 1) {
        address.family = AF_INET;
        return 0;
    }
    const auto* percent = strchr(node, '%');
    char literal[INET6_ADDRSTRLEN];
    const char* text = node;
    if (percent) {
        const auto size = size_t(percent - node);
        if (size >= sizeof(literal))
            return EAI_NONAME;
        memcpy(literal, node, size);
        literal[size] = 0;
        text = literal;
    }
    if (inet_pton(AF_INET6, text, address.bytes) != 1)
        return EAI_NONAME;
    address.family = AF_INET6;
    if (percent && !number(percent + 1, UINT32_MAX, address.scope))
        return EAI_NONAME;
    return 0;
}

void format(const Address& address, char* output, size_t capacity) {
    inet_ntop(address.family, address.bytes, output, socklen_t(capacity));
    if (address.family == AF_INET6 && address.scope) {
        char* end = output + strlen(output);
        *end++ = '%';
        decimal(end, address.scope);
    }
}
}

extern "C" {
void freeaddrinfo(addrinfo* result) {
    while (result) {
        auto* next = result->ai_next;
        free(result);
        result = next;
    }
}

int getaddrinfo(const char* node, const char* service, const addrinfo* hints, addrinfo** result) {
    if (!result)
        return EAI_FAIL;
    *result = nullptr;
    const addrinfo hint = hints ? *hints : addrinfo{};
    if (hint.ai_flags & ~ai_known)
        return EAI_BADFLAGS;
    if (hint.ai_family != AF_UNSPEC && hint.ai_family != AF_INET && hint.ai_family != AF_INET6)
        return EAI_FAMILY;
    if (hint.ai_socktype && hint.ai_socktype != SOCK_STREAM && hint.ai_socktype != SOCK_DGRAM)
        return EAI_SOCKTYPE;
    if (hint.ai_protocol && hint.ai_protocol != IPPROTO_TCP && hint.ai_protocol != IPPROTO_UDP)
        return EAI_SERVICE;
    if ((hint.ai_socktype == SOCK_STREAM && hint.ai_protocol == IPPROTO_UDP) ||
        (hint.ai_socktype == SOCK_DGRAM && hint.ai_protocol == IPPROTO_TCP))
        return EAI_SERVICE;
    if (!node && !service)
        return EAI_NONAME;
    int lookup_family = hint.ai_family;
    bool have_configured_v4 = true, have_configured_v6 = true;
    if (hint.ai_flags & AI_ADDRCONFIG) {
        const auto families = tunix_network_families();
        if (families < 0)
            return EAI_SYSTEM;
        have_configured_v4 = families & TUNIX_NET_FAMILY_IPV4;
        have_configured_v6 = families & TUNIX_NET_FAMILY_IPV6;
        if (hint.ai_family == AF_INET6)
            have_configured_v4 &= (hint.ai_flags & AI_V4MAPPED) != 0;
        if (hint.ai_family == AF_INET)
            have_configured_v6 = false;
        if (!have_configured_v4 && !have_configured_v6)
            return EAI_NONAME;
        if (!have_configured_v6)
            lookup_family = AF_INET;
        else if (!have_configured_v4)
            lookup_family = AF_INET6;
    }
    uint32_t port = 0;
    uint16_t ports[2]{};
    bool protocols[2]{true, true};
    if (service && !number(service, 65535, port)) {
        if (hint.ai_flags & AI_NUMERICSERV)
            return EAI_NONAME;
        protocols[0] = protocols[1] = false;
        const int error = netdb::services(service, 0, hint.ai_protocol, ports, protocols);
        if (error)
            return error;
        if (!protocols[0] && !protocols[1])
            return EAI_SERVICE;
    } else
        ports[0] = ports[1] = uint16_t(port);
    netdb::Addresses resolved;
    unsigned& count = resolved.count;
    if (!node) {
        if (lookup_family != AF_INET && have_configured_v6) {
            auto& address = resolved.values[count++];
            address.family = AF_INET6;
            if (!(hint.ai_flags & AI_PASSIVE))
                address.bytes[15] = 1;
        }
        if (lookup_family != AF_INET6 && have_configured_v4) {
            auto& address = resolved.values[count++];
            address.family = AF_INET;
            if (!(hint.ai_flags & AI_PASSIVE)) {
                address.bytes[0] = 127;
                address.bytes[3] = 1;
            }
        }
    } else {
        auto& address = resolved.values[0];
        if (parse(node, address)) {
            if (hint.ai_flags & AI_NUMERICHOST)
                return EAI_NONAME;
            const int flags = have_configured_v4 ? hint.ai_flags : hint.ai_flags & ~AI_V4MAPPED;
            const auto error = netdb::forward(node, lookup_family, flags, resolved);
            if (error)
                return error;
        } else
            count = 1;
    }
    auto* addresses = resolved.values;
    // Mapping is a family-selection rule, never an IPv6 connectivity claim.
    bool have_v6 = false;
    for (unsigned i = 0; i < count; ++i)
        have_v6 |= addresses[i].family == AF_INET6;
    unsigned selected = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto a = addresses[i];
        if (a.family == AF_INET ? !have_configured_v4 : !have_configured_v6)
            continue;
        if (hint.ai_family == AF_INET6 && a.family == AF_INET) {
            if (!(hint.ai_flags & AI_V4MAPPED) || (have_v6 && !(hint.ai_flags & AI_ALL)))
                continue;
            memmove(a.bytes + 12, a.bytes, 4);
            memset(a.bytes, 0, 10);
            a.bytes[10] = a.bytes[11] = 255;
            a.family = AF_INET6;
        }
        if (hint.ai_family != AF_UNSPEC && hint.ai_family != a.family)
            continue;
        addresses[selected++] = a;
    }
    count = selected;
    if (!count)
        return EAI_NONAME;
    if (node && (hint.ai_flags & AI_CANONNAME) && !*resolved.canonical)
        format(addresses[0], resolved.canonical, sizeof(resolved.canonical));
    addrinfo* first = nullptr;
    addrinfo** tail = &first;
    for (unsigned i = 0; i < count; ++i)
        for (int type = SOCK_STREAM; type <= SOCK_DGRAM; ++type) {
            const int protocol = type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
            if (!protocols[type == SOCK_STREAM ? 0 : 1] ||
                (hint.ai_socktype && hint.ai_socktype != type) ||
                (hint.ai_protocol && hint.ai_protocol != protocol))
                continue;
            const auto canonical_bytes = !first && node && (hint.ai_flags & AI_CANONNAME)
                                             ? strlen(resolved.canonical) + 1
                                             : 0;
            auto* entry = static_cast<Result*>(calloc(1, sizeof(Result) + canonical_bytes));
            if (!entry) {
                freeaddrinfo(first);
                return EAI_MEMORY;
            }
            entry->info.ai_flags = hint.ai_flags;
            entry->info.ai_family = addresses[i].family;
            entry->info.ai_socktype = type;
            entry->info.ai_protocol = protocol;
            entry->info.ai_addr = reinterpret_cast<sockaddr*>(&entry->address);
            if (addresses[i].family == AF_INET) {
                sockaddr_in value{};
                value.sin_family = AF_INET;
                value.sin_port = htons(ports[type == SOCK_STREAM ? 0 : 1]);
                memcpy(&value.sin_addr, addresses[i].bytes, 4);
                memcpy(&entry->address, &value, sizeof(value));
                entry->info.ai_addrlen = sizeof(value);
            } else {
                sockaddr_in6 value{};
                value.sin6_family = AF_INET6;
                value.sin6_port = htons(ports[type == SOCK_STREAM ? 0 : 1]);
                memcpy(&value.sin6_addr, addresses[i].bytes, 16);
                value.sin6_scope_id = addresses[i].scope;
                memcpy(&entry->address, &value, sizeof(value));
                entry->info.ai_addrlen = sizeof(value);
            }
            if (canonical_bytes) {
                entry->info.ai_canonname = reinterpret_cast<char*>(entry + 1);
                memcpy(entry->info.ai_canonname, resolved.canonical, canonical_bytes);
            }
            *tail = &entry->info;
            tail = &entry->info.ai_next;
        }
    if (!first)
        return EAI_SERVICE;
    *result = first;
    return 0;
}

int getnameinfo(const sockaddr* address, socklen_t length, char* host, socklen_t host_size,
                char* service, socklen_t service_size, int flags) {
    if (flags & ~ni_known)
        return EAI_BADFLAGS;
    if (!address || length < sizeof(sa_family_t))
        return EAI_FAMILY;
    sa_family_t family;
    memcpy(&family, address, sizeof(family));
    Address value{};
    value.family = family;
    uint16_t port;
    if (family == AF_INET && length >= sizeof(sockaddr_in)) {
        sockaddr_in input;
        memcpy(&input, address, sizeof(input));
        memcpy(value.bytes, &input.sin_addr, 4);
        port = ntohs(input.sin_port);
    } else if (family == AF_INET6 && length >= sizeof(sockaddr_in6)) {
        sockaddr_in6 input;
        memcpy(&input, address, sizeof(input));
        memcpy(value.bytes, &input.sin6_addr, 16);
        value.scope = input.sin6_scope_id;
        port = ntohs(input.sin6_port);
    } else
        return EAI_FAMILY;
    const bool want_host = host && host_size, want_service = service && service_size;
    if (!want_host && !want_service)
        return EAI_NONAME;
    char numeric_host[NI_MAXHOST], numeric_service[NI_MAXSERV];
    format(value, numeric_host, sizeof(numeric_host));
    decimal(numeric_service, port);
    if (want_host && !(flags & NI_NUMERICHOST)) {
        char named[NI_MAXHOST];
        const int error = netdb::reverse(value, named);
        if (!error)
            strcpy(numeric_host, named);
        else if (flags & NI_NAMEREQD)
            return error;
        // NI_NOFQDN does not shorten remote names. Tunix has no configured local
        // DNS domain yet; builtin localhost is already a short local name.
    }
    if (want_service && !(flags & NI_NUMERICSERV)) {
        uint16_t ports[2]{};
        bool found[2]{};
        char named[NI_MAXSERV]{};
        const int error = netdb::services(
            nullptr, port, (flags & NI_DGRAM) ? IPPROTO_UDP : IPPROTO_TCP, ports, found, named);
        if (error)
            return error;
        if (*named)
            strcpy(numeric_service, named);
    }
    if ((want_host && strlen(numeric_host) + 1 > host_size) ||
        (want_service && strlen(numeric_service) + 1 > service_size))
        return EAI_OVERFLOW;
    if (want_host)
        memcpy(host, numeric_host, strlen(numeric_host) + 1);
    if (want_service)
        memcpy(service, numeric_service, strlen(numeric_service) + 1);
    return 0;
}

const char* gai_strerror(int error) {
    switch (error) {
    case 0:
        return "Success";
    case EAI_BADFLAGS:
        return "Invalid resolver flags";
    case EAI_NONAME:
        return "Name or service is not known";
    case EAI_AGAIN:
        return "Temporary name resolution failure";
    case EAI_FAIL:
        return "Name resolution failure";
    case EAI_FAMILY:
        return "Unsupported address family";
    case EAI_SOCKTYPE:
        return "Unsupported socket type";
    case EAI_SERVICE:
        return "Unsupported service or protocol";
    case EAI_MEMORY:
        return "Memory allocation failed";
    case EAI_SYSTEM:
        return "System error; consult errno";
    case EAI_OVERFLOW:
        return "Result buffer too small";
    default:
        return "Unknown resolver error";
    }
}
}
