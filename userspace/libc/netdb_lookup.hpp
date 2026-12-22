// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <netdb.h>
#include <tunix/dns_text.hpp>
#include <tunix/resolver.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>

namespace netdb {
struct Address {
    int family{};
    uint8_t bytes[16]{};
    uint32_t scope{};
};

struct Addresses {
private:
    Address small_[4]{};
    unsigned capacity_ = sizeof(small_) / sizeof(*small_);

public:
    Address* values = small_;
    unsigned count{};
    char canonical[NI_MAXHOST]{};

    Addresses() = default;
    Addresses(const Addresses&) = delete;
    Addresses& operator=(const Addresses&) = delete;

    ~Addresses() {
        if (values != small_)
            free(values);
    }

    void clear() {
        count = 0;
        canonical[0] = 0;
    }

    bool reserve(unsigned wanted) {
        if (wanted <= capacity_)
            return true;
        auto* storage = static_cast<Address*>(malloc(size_t(wanted) * sizeof(Address)));
        if (!storage)
            return false;
        memcpy(storage, values, count * sizeof(Address));
        if (values != small_)
            free(values);
        values = storage;
        capacity_ = wanted;
        return true;
    }

    bool add(const Address& a) {
        for (unsigned i = 0; i < count; ++i)
            if (values[i].family == a.family && values[i].scope == a.scope &&
                !memcmp(values[i].bytes, a.bytes, 16))
                return true;
        if (count == capacity_ && (capacity_ > UINT32_MAX / 2 || !reserve(capacity_ * 2)))
            return false;
        values[count++] = a;
        return true;
    }
};

/** Stream the caller's namespace-local database. The input buffer sets the
 * read size; only a line that outgrows the inline workspace allocates memory.
 * No cached file or parser state survives the lookup.
 */
class TextFile {
    int fd_ = -1;
    char buffer_[4096], small_[256];
    char* line_ = small_;
    size_t at_{}, end_{}, capacity_ = sizeof(small_);

    bool reserve(size_t used, size_t extra) {
        if (extra >= SIZE_MAX - used) {
            error = EOVERFLOW;
            return false;
        }
        const auto needed = used + extra + 1;
        if (needed <= capacity_)
            return true;
        size_t grown = capacity_ <= SIZE_MAX / 2 ? capacity_ * 2 : needed;
        if (grown < needed)
            grown = needed;
        auto* replacement =
            static_cast<char*>(line_ == small_ ? malloc(grown) : realloc(line_, grown));
        if (!replacement) {
            error = ENOMEM;
            return false;
        }
        if (line_ == small_)
            memcpy(replacement, small_, used);
        line_ = replacement;
        capacity_ = grown;
        return true;
    }

public:
    int error{};

    explicit TextFile(const char* path) {
        fd_ = open(path, O_RDONLY | O_CLOEXEC);
        if (fd_ < 0 && errno != ENOENT && errno != ENOTDIR && errno != EACCES && errno != EPERM)
            error = errno;
    }

    TextFile(const TextFile&) = delete;
    TextFile& operator=(const TextFile&) = delete;

    ~TextFile() {
        const auto saved = errno;
        if (fd_ >= 0)
            close(fd_);
        if (line_ != small_)
            free(line_);
        errno = saved;
    }

    char* line() {
        if (fd_ < 0 || error)
            return nullptr;
        size_t used = 0;
        for (;;) {
            if (at_ == end_) {
                ssize_t got;
                do {
                    got = read(fd_, buffer_, sizeof(buffer_));
                } while (got < 0 && errno == EINTR);
                if (got <= 0) {
                    if (got < 0)
                        error = errno;
                    line_[used] = 0;
                    return got == 0 && used ? line_ : nullptr;
                }
                at_ = 0;
                end_ = size_t(got);
            }
            const auto* first = buffer_ + at_;
            const auto* newline = static_cast<const char*>(memchr(first, '\n', end_ - at_));
            const auto span = newline ? size_t(newline - first) : end_ - at_;
            if (memchr(first, 0, span)) {
                error = EINVAL;
                return nullptr;
            }
            if (!reserve(used, span))
                return nullptr;
            memcpy(line_ + used, first, span);
            used += span;
            at_ += span + bool(newline);
            if (newline) {
                line_[used] = 0;
                return line_;
            }
        }
    }
};

inline char* word(char*& at) {
    while (*at == ' ' || *at == '\t' || *at == '\r')
        ++at;
    if (!*at || *at == '#')
        return nullptr;
    char* begin = at;
    while (*at && *at != ' ' && *at != '\t' && *at != '\r' && *at != '#')
        ++at;
    if (*at == '#')
        *at = 0;
    else if (*at)
        *at++ = 0;
    return begin;
}

inline bool equal(const char* a, const char* b) {
    uint8_t x[256], y[256];
    uint32_t nx, ny;
    return tunix::dns::encode(a, x, nx) && tunix::dns::encode(b, y, ny) && nx == ny &&
           !memcmp(x, y, nx);
}

inline int file_error(int error) {
    if (!error)
        return 0;
    if (error == ENOMEM)
        return EAI_MEMORY;
    errno = error;
    return EAI_SYSTEM;
}

inline int hosts(const char* name, const Address* reverse, Addresses& out) {
    TextFile file("/etc/hosts");
    while (auto* at = file.line()) {
        char* ip = word(at);
        char* canonical = word(at);
        if (!ip || !canonical || strlen(canonical) >= sizeof(out.canonical))
            continue;
        Address a;
        a.family = inet_pton(AF_INET, ip, a.bytes) == 1 ? AF_INET : AF_INET6;
        if (a.family == AF_INET6 && inet_pton(AF_INET6, ip, a.bytes) != 1)
            continue;
        bool match = reverse ? a.family == reverse->family && !memcmp(a.bytes, reverse->bytes, 16)
                             : equal(name, canonical);
        for (char* alias = word(at); alias; alias = word(at))
            if (!reverse && equal(name, alias))
                match = true;
        if (!match)
            continue;
        uint8_t wire[256];
        uint32_t bytes;
        if (!tunix::dns::encode(canonical, wire, bytes))
            continue;
        if (!out.count)
            memcpy(out.canonical, canonical, strlen(canonical) + 1);
        if (!out.add(a))
            return EAI_MEMORY;
    }
    return file_error(file.error);
}

/** Per-protocol service ports, preserving entries whose TCP/UDP ports differ. */
inline int services(const char* name, unsigned port, int protocol, uint16_t (&ports)[2],
                    bool (&found)[2], char* reverse = nullptr) {
    TextFile file("/etc/services");
    while (auto* at = file.line()) {
        char* canonical = word(at);
        char* value = word(at);
        if (!canonical || !value)
            continue;
        char* slash = strchr(value, '/');
        if (!slash)
            continue;
        *slash++ = 0;
        int index = !strcmp(slash, "tcp") ? 0 : !strcmp(slash, "udp") ? 1 : -1;
        if (index < 0 || (protocol && protocol != (index ? IPPROTO_UDP : IPPROTO_TCP)))
            continue;
        unsigned number = 0;
        bool valid = *value;
        for (char* p = value; *p; ++p) {
            if (*p < '0' || *p > '9' || number > (65535 - unsigned(*p - '0')) / 10) {
                valid = false;
                break;
            }
            number = number * 10 + unsigned(*p - '0');
        }
        if (!valid)
            continue;
        bool match = name ? !strcmp(name, canonical) : port == number;
        for (char* alias = word(at); alias; alias = word(at))
            if (name && !strcmp(name, alias))
                match = true;
        if (!match)
            continue;
        if (reverse) {
            if (!*reverse && strlen(canonical) < NI_MAXSERV)
                strcpy(reverse, canonical);
        } else if (!found[index]) {
            found[index] = true;
            ports[index] = uint16_t(number);
        }
    }
    return file_error(file.error);
}

inline int status(unsigned status) {
    switch (status) {
    case TU_RESOLVE_SUCCESS:
        return 0;
    case TU_RESOLVE_TIMEOUT:
    case TU_RESOLVE_UNAVAILABLE:
    case TU_RESOLVE_RESOURCE:
    case TU_RESOLVE_STOPPED:
        return EAI_AGAIN;
    case TU_RESOLVE_CANCELLED:
        errno = ECANCELED;
        return EAI_SYSTEM;
    default:
        return EAI_FAIL;
    }
}

struct Request {
    int fd = -1, error{}, system_error{};
    unsigned type{};

    Request() = default;
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;

    ~Request() {
        const int saved = errno;
        if (fd >= 0)
            close(fd);
        errno = saved;
    }

    void start(const char* name, unsigned kind, bool paged = false) {
        type = kind;
        tunix_resolve_query q{};
        q.version = TUNIX_RESOLVE_VERSION;
        q.size = sizeof(q);
        q.type = uint16_t(kind);
        if (paged)
            q.flags |= TUNIX_RESOLVE_PAGED;
        if (!tunix::dns::encode(name, q.name, q.name_bytes)) {
            error = EAI_NONAME;
            return;
        }
        const auto length = strlen(name);
        if (kind != TU_RESOLVE_PTR && !tunix::dns::absolute(name, length))
            q.flags |= TUNIX_RESOLVE_SEARCH;
        fd = tunix_resolve_start(&q);
        if (fd < 0) {
            error = EAI_SYSTEM;
            system_error = errno;
        }
    }

    int finish(tunix_resolve_target_page& r) {
        if (error) {
            if (error == EAI_SYSTEM)
                errno = system_error;
            return error;
        }
        const auto n = read(fd, &r, sizeof(r));
        if (n < 0)
            return EAI_SYSTEM;
        if (n != sizeof(r) || r.version != TUNIX_RESOLVE_VERSION || r.size != sizeof(r) ||
            r.offset || r.total > UINT16_MAX || r.count > TUNIX_RESOLVE_TARGETS ||
            r.count != (r.total < TUNIX_RESOLVE_TARGETS ? r.total : TUNIX_RESOLVE_TARGETS))
            return EAI_FAIL;
        const int error = status(r.status);
        if (error)
            return error;
        if (r.kind == TU_RESOLVE_NODATA || r.kind == TU_RESOLVE_NXDOMAIN)
            return EAI_NONAME;
        if (r.kind != TU_RESOLVE_POSITIVE)
            return EAI_FAIL;
        return 0;
    }

    int finish(Addresses& out) {
        if (error) {
            if (error == EAI_SYSTEM)
                errno = system_error;
            return error;
        }
        tunix_resolve_address_page first{};
        char queried[NI_MAXHOST];
        do {
            tunix_resolve_address_page r{};
            const auto n = read(fd, &r, sizeof(r));
            if (n < 0)
                return EAI_SYSTEM;
            if (n != sizeof(r) || r.version != TUNIX_RESOLVE_VERSION || r.size != sizeof(r) ||
                r.offset != out.count || r.offset > r.total || r.total > 2u * UINT16_MAX ||
                r.ipv6_total > r.total || r.count > TUNIX_RESOLVE_PAGE_ADDRESSES ||
                r.count > r.total - r.offset)
                return EAI_FAIL;
            if (!out.count) {
                if (const auto failure = status(r.status))
                    return !r.total ? failure : EAI_FAIL;
                if (r.kind == TU_RESOLVE_NXDOMAIN || r.kind == TU_RESOLVE_NODATA)
                    return !r.total ? EAI_NONAME : EAI_FAIL;
                if (r.kind != TU_RESOLVE_POSITIVE || !r.total ||
                    (type == TU_RESOLVE_A && r.ipv6_total) ||
                    (type == TU_RESOLVE_AAAA && r.ipv6_total != r.total) ||
                    !tunix::dns::decode(r.canonical, r.canonical_bytes, out.canonical,
                                        sizeof(out.canonical)) ||
                    !tunix::dns::decode(r.queried, r.queried_bytes, queried, sizeof(queried)))
                    return EAI_FAIL;
                if (!out.reserve(r.total))
                    return EAI_MEMORY;
                first = r;
            } else if (r.total != first.total || r.ipv6_total != first.ipv6_total ||
                       r.status != first.status || r.kind != first.kind ||
                       r.canonical_bytes != first.canonical_bytes ||
                       r.queried_bytes != first.queried_bytes ||
                       memcmp(r.canonical, first.canonical, first.canonical_bytes) ||
                       memcmp(r.queried, first.queried, first.queried_bytes))
                return EAI_FAIL;
            if (!r.count)
                return EAI_FAIL;
            for (unsigned i = 0; i < r.count; ++i) {
                Address a;
                a.family = out.count < r.ipv6_total ? AF_INET6 : AF_INET;
                memcpy(a.bytes, r.addresses[i], a.family == AF_INET ? 4 : 16);
                out.values[out.count++] = a;
            }
        } while (out.count < first.total);
        return 0;
    }
};

inline int forward(const char* name, int family, int flags, Addresses& out) {
    int error = hosts(name, nullptr, out);
    if (error)
        return error;
    bool applicable = false;
    for (unsigned i = 0; i < out.count; ++i)
        applicable |= family == AF_UNSPEC || out.values[i].family == family ||
                      (family == AF_INET6 && (flags & AI_V4MAPPED));
    if (applicable)
        return 0;
    out.clear();
    // Localhost remains usable without provider admission or filesystem access.
    if (equal(name, "localhost")) {
        Address a;
        a.family = AF_INET6;
        a.bytes[15] = 1;
        out.add(a);
        a = {};
        a.family = AF_INET;
        a.bytes[0] = 127;
        a.bytes[3] = 1;
        out.add(a);
        strcpy(out.canonical, "localhost");
        return 0;
    }
    const bool v4 = family != AF_INET6 || (flags & AI_V4MAPPED), v6 = family != AF_INET;
    Request request;
    request.start(name,
                  v4 && v6 ? TU_RESOLVE_ADDRESSES
                  : v4     ? TU_RESOLVE_A
                           : TU_RESOLVE_AAAA,
                  true);
    return request.finish(out);
}

inline int reverse(const Address& value, char (&host)[NI_MAXHOST]) {
    Address key = value;
    const uint8_t mapped[12]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
    if (value.family == AF_INET6 && !memcmp(value.bytes, mapped, 12)) {
        key = {};
        key.family = AF_INET;
        memcpy(key.bytes, value.bytes + 12, 4);
    }
    Addresses local;
    int error = hosts(nullptr, &key, local);
    if (error)
        return error;
    if (local.count) {
        strcpy(host, local.canonical);
        return 0;
    }
    if ((key.family == AF_INET && key.bytes[0] == 127) ||
        (key.family == AF_INET6 &&
         IN6_IS_ADDR_LOOPBACK(reinterpret_cast<const in6_addr*>(key.bytes)))) {
        strcpy(host, "localhost");
        return 0;
    }
    char name[128];
    size_t at = 0;
    if (key.family == AF_INET) {
        for (int i = 3; i >= 0; --i) {
            const unsigned n = key.bytes[i];
            if (n >= 100)
                name[at++] = char('0' + n / 100);
            if (n >= 10)
                name[at++] = char('0' + n / 10 % 10);
            name[at++] = char('0' + n % 10);
            name[at++] = '.';
        }
        strcpy(name + at, "in-addr.arpa");
    } else {
        bool any = false;
        for (auto c : key.bytes)
            any |= c != 0;
        if (!any)
            return EAI_NONAME;
        constexpr char hex[] = "0123456789abcdef";
        for (int i = 15; i >= 0; --i) {
            name[at++] = hex[key.bytes[i] & 15];
            name[at++] = '.';
            name[at++] = hex[key.bytes[i] >> 4];
            name[at++] = '.';
        }
        strcpy(name + at, "ip6.arpa");
    }
    Request request;
    request.start(name, TU_RESOLVE_PTR, true);
    tunix_resolve_target_page r{};
    error = request.finish(r);
    if (error)
        return error;
    if (!r.count || r.targets_bytes[0] > TUNIX_RESOLVE_NAME_BYTES ||
        !tunix::dns::decode(r.targets[0], r.targets_bytes[0], host, sizeof(host)))
        return EAI_FAIL;
    return 0;
}
}
