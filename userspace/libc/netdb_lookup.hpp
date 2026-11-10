#pragma once
#include <netdb.h>
#include <tunix/dns_text.hpp>
#include <tunix/resolver.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <errno.h>

namespace netdb {
struct Address {
    int family{};
    uint8_t bytes[16]{};
    uint32_t scope{};
};

struct Addresses {
    Address values[64]{};
    unsigned count{};
    char canonical[NI_MAXHOST]{};

    bool add(const Address& a) {
        for (unsigned i = 0; i < count; ++i)
            if (values[i].family == a.family && values[i].scope == a.scope &&
                !memcmp(values[i].bytes, a.bytes, 16))
                return true;
        if (count == 64)
            return false;
        values[count++] = a;
        return true;
    }
};

/** Caller-namespace text files. Bounded buffered reads reject whole oversized
 * inputs, embedded NUL and oversized lines, rather than publish a partial match.
 * No process-global file/cache state survives namespace changes or fork.
 */
class TextFile {
    int fd_ = -1;
    char buffer_[4096];
    size_t at_{}, end_{}, total_{};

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
        errno = saved;
    }

    bool line(char (&out)[4096]) {
        if (fd_ < 0 || error)
            return false;
        unsigned n = 0;
        for (;;) {
            if (at_ == end_) {
                ssize_t got;
                do {
                    got = read(fd_, buffer_, sizeof(buffer_));
                } while (got < 0 && errno == EINTR);
                if (got <= 0) {
                    if (got < 0)
                        error = errno;
                    out[n] = 0;
                    return got == 0 && n;
                }
                at_ = 0;
                end_ = size_t(got);
                total_ += end_;
                if (total_ > 1024 * 1024) {
                    error = EOVERFLOW;
                    return false;
                }
            }
            const char c = buffer_[at_++];
            if (!c) {
                error = EINVAL;
                return false;
            }
            if (c == '\n') {
                out[n] = 0;
                return true;
            }
            if (n + 1 == sizeof(out)) {
                error = EOVERFLOW;
                return false;
            }
            out[n++] = c;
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
    errno = error;
    return EAI_SYSTEM;
}

inline int hosts(const char* name, const Address* reverse, Addresses& out) {
    TextFile file("/etc/hosts");
    char line[4096];
    while (file.line(line)) {
        char* at = line;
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
            return EAI_OVERFLOW;
    }
    return file_error(file.error);
}

/** Per-protocol service ports, preserving entries whose TCP/UDP ports differ. */
inline int services(const char* name, unsigned port, int protocol, uint16_t (&ports)[2],
                    bool (&found)[2], char* reverse = nullptr) {
    TextFile file("/etc/services");
    char line[4096];
    while (file.line(line)) {
        char* at = line;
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

    void start(const char* name, unsigned kind) {
        type = kind;
        tunix_resolve_query q{};
        q.version = TUNIX_RESOLVE_VERSION;
        q.size = sizeof(q);
        q.type = uint16_t(kind);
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

    int finish(tunix_resolve_result& r) {
        if (error) {
            if (error == EAI_SYSTEM)
                errno = system_error;
            return error;
        }
        const auto n = read(fd, &r, sizeof(r));
        if (n < 0)
            return EAI_SYSTEM;
        if (n != sizeof(r) || r.version != TUNIX_RESOLVE_VERSION || r.size != sizeof(r) ||
            r.type != type || r.flags || r.addresses_count > 32 || r.targets_count > 8)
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

    int finish(tunix_resolve_addresses_result& r) {
        if (error) {
            if (error == EAI_SYSTEM)
                errno = system_error;
            return error;
        }
        const auto n = read(fd, &r, sizeof(r));
        if (n < 0)
            return EAI_SYSTEM;
        if (n != sizeof(r) || r.version != TUNIX_RESOLVE_VERSION || r.size != sizeof(r) ||
            r.reserved || r.count > 64 || (r.count < 64 && (r.ipv6 >> r.count)))
            return EAI_FAIL;
        const int error = status(r.status);
        if (error)
            return error;
        if (r.kind == TU_RESOLVE_NXDOMAIN || r.kind == TU_RESOLVE_NODATA)
            return EAI_NONAME;
        return r.kind == TU_RESOLVE_POSITIVE && r.count ? 0 : EAI_FAIL;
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
    out = {};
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
    if (v4 && v6) {
        Request coupled;
        coupled.start(name, TU_RESOLVE_ADDRESSES);
        tunix_resolve_addresses_result r{};
        const int error = coupled.finish(r);
        if (error)
            return error;
        char queried[NI_MAXHOST];
        if (!tunix::dns::decode(r.canonical, r.canonical_bytes, out.canonical,
                                sizeof(out.canonical)) ||
            !tunix::dns::decode(r.queried, r.queried_bytes, queried, sizeof(queried)))
            return EAI_FAIL;
        for (unsigned i = 0; i < r.count; ++i) {
            Address a;
            a.family = (r.ipv6 & (uint64_t(1) << i)) ? AF_INET6 : AF_INET;
            memcpy(a.bytes, r.addresses[i], a.family == AF_INET ? 4 : 16);
            if (!out.add(a))
                return EAI_OVERFLOW;
        }
        return 0;
    }
    Request request;
    request.start(name, v4 ? TU_RESOLVE_A : TU_RESOLVE_AAAA);
    tunix_resolve_result r{};
    error = request.finish(r);
    if (error)
        return error;
    if (!r.addresses_count || r.targets_count ||
        !tunix::dns::decode(r.canonical, r.canonical_bytes, out.canonical,
                            sizeof(out.canonical)))
        return EAI_FAIL;
    for (unsigned i = 0; i < r.addresses_count; ++i) {
        Address value;
        value.family = v4 ? AF_INET : AF_INET6;
        memcpy(value.bytes, r.addresses[i], v4 ? 4 : 16);
        if (!out.add(value))
            return EAI_OVERFLOW;
    }
    return 0;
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
    request.start(name, TU_RESOLVE_PTR);
    tunix_resolve_result r{};
    error = request.finish(r);
    if (error)
        return error;
    if (!r.targets_count || r.addresses_count ||
        !tunix::dns::decode(r.targets[0], r.targets_bytes[0], host, sizeof(host)))
        return EAI_FAIL;
    return 0;
}
}
