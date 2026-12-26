// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// GNU NSS adapter. Reuse the native hosts parser, coupled A/AAAA lookup,
// paged reply validation and reverse DNS without linking two C libraries.
#include "../../userspace/libc/netdb_lookup.hpp"
#include <tunix/linux_loader.h>
#include <nss.h>
#include <sys/syscall.h>

extern "C" int tunix_resolve_start(const tunix_resolve_query* query) {
    return int(syscall(SYS_arch_prctl, TU_LX_RESOLVE_V1, query));
}

namespace {
struct Storage {
    char* cursor;
    size_t bytes;
    int *error, *resolver;

    template <class T> T* take(size_t count = 1) {
        size_t pad = -uintptr_t(cursor) & (alignof(T) - 1);
        if (pad > bytes || count > (bytes - pad) / sizeof(T))
            return nullptr;
        auto* result = reinterpret_cast<T*>(cursor + pad);
        cursor += pad + sizeof(T) * count;
        bytes -= pad + sizeof(T) * count;
        return result;
    }

    char* copy(const char* name) {
        const size_t size = strlen(name) + 1;
        auto* result = take<char>(size);
        if (result)
            memcpy(result, name, size);
        return result;
    }

    nss_status fail(int code = EAI_OVERFLOW) const {
        if (code == EAI_NONAME) {
            *resolver = HOST_NOT_FOUND;
            *error = ENOENT;
            return NSS_STATUS_NOTFOUND;
        }
        if (code == EAI_OVERFLOW || code == EAI_AGAIN) {
            *resolver = code == EAI_OVERFLOW ? NETDB_INTERNAL : TRY_AGAIN;
            *error = code == EAI_OVERFLOW ? ERANGE : EAGAIN;
            return NSS_STATUS_TRYAGAIN;
        }
        *resolver = NO_RECOVERY;
        *error = code == EAI_SYSTEM ? errno : code == EAI_MEMORY ? ENOMEM : EIO;
        return NSS_STATUS_UNAVAIL;
    }

    nss_status publish(const netdb::Addresses& items, int family, hostent& result, int32_t* ttl,
                       char** canonical) {
        auto* name = copy(items.canonical);
        auto** data = take<char*>(items.count + 2);
        if (!name || !data)
            return fail();
        unsigned count = 0;
        const int width = family == AF_INET ? 4 : 16;
        for (unsigned i = 0; i < items.count; ++i) {
            const auto& item = items.values[i];
            if (item.family != family)
                continue;
            auto* bytes = take<uint32_t>(width / 4);
            if (!bytes)
                return fail();
            memcpy(bytes, item.bytes, width);
            data[count++] = reinterpret_cast<char*>(bytes);
        }
        if (!count)
            return fail(EAI_NONAME);
        data[count] = nullptr;
        result = {name, data + count, family, width, data};
        if (canonical)
            *canonical = name;
        if (ttl)
            *ttl = 0; // network-srv owns caching, including scope changes.
        return NSS_STATUS_SUCCESS;
    }
};
} // namespace

extern "C" {
nss_status _nss_tunix_gethostbyname4_r(const char* name, gaih_addrtuple** output, char* buffer,
                                       size_t length, int* error, int* resolver, int32_t* ttl) {
    Storage storage{buffer, length, error, resolver};
    netdb::Addresses items;
    if (auto code = netdb::forward(name, AF_UNSPEC, 0, items))
        return storage.fail(code);
    if (!items.count)
        return storage.fail(EAI_NONAME);
    auto* tuples = storage.take<gaih_addrtuple>(items.count);
    auto* canonical = storage.copy(items.canonical);
    if (!tuples || !canonical)
        return storage.fail();
    for (unsigned i = 0; i < items.count; ++i) {
        const auto& item = items.values[i];
        auto& t = tuples[i];
        t.next = i + 1 < items.count ? &tuples[i + 1] : nullptr;
        t.name = i ? nullptr : canonical;
        t.family = item.family;
        memcpy(t.addr, item.bytes, sizeof(t.addr));
        t.scopeid = item.scope;
    }
    if (*output)
        **output = *tuples;
    else
        *output = tuples;
    if (ttl)
        *ttl = 0;
    return NSS_STATUS_SUCCESS;
}

nss_status _nss_tunix_gethostbyname3_r(const char* name, int family, hostent* result, char* buffer,
                                       size_t length, int* error, int* resolver, int32_t* ttl,
                                       char** canonical) {
    Storage storage{buffer, length, error, resolver};
    if (family != AF_INET && family != AF_INET6)
        return storage.fail(EAI_FAMILY);
    netdb::Addresses items;
    if (auto code = netdb::forward(name, family, 0, items))
        return storage.fail(code);
    return storage.publish(items, family, *result, ttl, canonical);
}

nss_status _nss_tunix_gethostbyname2_r(const char* name, int family, hostent* result, char* buffer,
                                       size_t length, int* error, int* resolver) {
    return _nss_tunix_gethostbyname3_r(name, family, result, buffer, length, error, resolver,
                                       nullptr, nullptr);
}

nss_status _nss_tunix_gethostbyname_r(const char* name, hostent* result, char* buffer,
                                      size_t length, int* error, int* resolver) {
    return _nss_tunix_gethostbyname2_r(name, AF_INET, result, buffer, length, error, resolver);
}

nss_status _nss_tunix_gethostbyaddr2_r(const void* address, socklen_t size, int family,
                                       hostent* result, char* buffer, size_t length, int* error,
                                       int* resolver, int32_t* ttl) {
    Storage storage{buffer, length, error, resolver};
    if (!((family == AF_INET && size == 4) || (family == AF_INET6 && size == 16)))
        return storage.fail(EAI_FAMILY);
    netdb::Address key{family};
    memcpy(key.bytes, address, size);
    netdb::Addresses items;
    if (auto code = netdb::reverse(key, items.canonical))
        return storage.fail(code);
    items.add(key);
    return storage.publish(items, family, *result, ttl, nullptr);
}

nss_status _nss_tunix_gethostbyaddr_r(const void* address, socklen_t size, int family,
                                      hostent* result, char* buffer, size_t length, int* error,
                                      int* resolver) {
    return _nss_tunix_gethostbyaddr2_r(address, size, family, result, buffer, length, error,
                                       resolver, nullptr);
}
}
