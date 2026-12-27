// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <netdb.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace {
thread_local int host_error;

// Keep the obsolete, borrowed hostent interface on the same resolution path as
// modern clients. In particular, a reverse lookup must not resolve the PTR name
// a second time and substitute a different address.
struct Host {
    hostent entry;
    char* no_alias;
};

pthread_key_t host_key;
pthread_once_t once = PTHREAD_ONCE_INIT;
int key_error;

void create_key() {
    key_error = pthread_key_create(&host_key, free);
}

hostent* failure(int error) {
    host_error = error == EAI_AGAIN    ? TRY_AGAIN
                 : error == EAI_NONAME ? HOST_NOT_FOUND
                                       : NO_RECOVERY;
    return nullptr;
}

hostent* publish(const char* name, int family, const addrinfo* addresses) {
    size_t count = 0;
    for (auto* item = addresses; item; item = item->ai_next)
        ++count;
    if (!count)
        return failure(EAI_NONAME);
    const size_t width = family == AF_INET ? sizeof(in_addr) : sizeof(in6_addr);
    const size_t length = strlen(name) + 1;
    constexpr size_t header = sizeof(Host) + sizeof(char*);
    if (length > SIZE_MAX - header ||
        count > (SIZE_MAX - header - length) / (sizeof(char*) + width))
        return failure(EAI_MEMORY);
    if (pthread_once(&once, create_key) || key_error)
        return failure(EAI_MEMORY);

    // One allocation for the complete result, released at thread exit. Keep
    // the old one alive until after copying inputs which may point into it.
    auto* block = static_cast<Host*>(malloc(header + count * (sizeof(char*) + width) + length));
    if (!block)
        return failure(EAI_MEMORY);
    auto** list = reinterpret_cast<char**>(block + 1);
    char* next = reinterpret_cast<char*>(list + count + 1);
    block->no_alias = nullptr;
    block->entry = {next + count * width, &block->no_alias, family, int(width), list};
    memcpy(block->entry.h_name, name, length);
    for (auto* item = addresses; item; item = item->ai_next) {
        *list++ = next;
        if (family == AF_INET)
            memcpy(next, &reinterpret_cast<const sockaddr_in*>(item->ai_addr)->sin_addr, width);
        else
            memcpy(next, &reinterpret_cast<const sockaddr_in6*>(item->ai_addr)->sin6_addr, width);
        next += width;
    }
    *list = nullptr;
    void* previous = pthread_getspecific(host_key);
    if (pthread_setspecific(host_key, block)) {
        free(block);
        return failure(EAI_MEMORY);
    }
    free(previous);
    host_error = 0;
    return &block->entry;
}

constexpr struct Protocol {
    const char* name;
    int number;
} protocols[] = {{"ip", IPPROTO_IP},   {"icmp", IPPROTO_ICMP}, {"tcp", IPPROTO_TCP},
                 {"udp", IPPROTO_UDP}, {"ipv6", IPPROTO_IPV6}, {"ipv6-icmp", IPPROTO_ICMPV6},
                 {"raw", IPPROTO_RAW}};

protoent* protocol(const Protocol& p) {
    static thread_local protoent entry;
    static thread_local char name[sizeof("ipv6-icmp")];
    static thread_local char* empty;
    strcpy(name, p.name);
    empty = nullptr;
    entry = {name, &empty, p.number};
    return &entry;
}
} // namespace

extern "C" {
int* __h_errno_location() {
    return &host_error;
}

hostent* gethostbyname(const char* name) {
    return gethostbyname2(name, AF_INET);
}

hostent* gethostbyname2(const char* name, int family) {
    if (!name || (family != AF_INET && family != AF_INET6))
        return failure(EAI_FAMILY);
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_flags = AI_CANONNAME;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* answers;
    int error = getaddrinfo(name, nullptr, &hints, &answers);
    if (error)
        return failure(error);
    hostent* result =
        publish(answers->ai_canonname ? answers->ai_canonname : name, family, answers);
    freeaddrinfo(answers);
    return result;
}

hostent* gethostbyaddr(const void* data, socklen_t size, int family) {
    if (!data)
        return failure(EAI_NONAME);
    sockaddr_in v4{};
    sockaddr_in6 v6{};
    addrinfo answer{};
    if (family == AF_INET && size == sizeof(in_addr)) {
        v4.sin_family = AF_INET;
        memcpy(&v4.sin_addr, data, size);
        answer.ai_addr = reinterpret_cast<sockaddr*>(&v4);
        answer.ai_addrlen = sizeof(v4);
    } else if (family == AF_INET6 && size == sizeof(in6_addr)) {
        v6.sin6_family = AF_INET6;
        memcpy(&v6.sin6_addr, data, size);
        answer.ai_addr = reinterpret_cast<sockaddr*>(&v6);
        answer.ai_addrlen = sizeof(v6);
    } else {
        return failure(EAI_FAMILY);
    }
    char name[NI_MAXHOST];
    int error =
        getnameinfo(answer.ai_addr, answer.ai_addrlen, name, sizeof(name), nullptr, 0, NI_NAMEREQD);
    return error ? failure(error) : publish(name, family, &answer);
}

protoent* getprotobyname(const char* name) {
    for (const auto& p : protocols)
        if (!strcasecmp(name, p.name))
            return protocol(p);
    return nullptr;
}

protoent* getprotobynumber(int number) {
    for (const auto& p : protocols)
        if (number == p.number)
            return protocol(p);
    return nullptr;
}
}
