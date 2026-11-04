#include <netdb.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr int ai_known = AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_NUMERICSERV | AI_V4MAPPED |
                         AI_ALL | AI_ADDRCONFIG;
constexpr int ni_known = NI_NUMERICHOST | NI_NUMERICSERV | NI_NOFQDN | NI_NAMEREQD | NI_DGRAM;

struct Result {
    addrinfo info{}; // First field: freeaddrinfo releases exactly this allocation.
    sockaddr_storage address{};
    char canonical[INET6_ADDRSTRLEN + 11]{};
};

struct Address {
    int family;
    uint8_t bytes[16]{};
    uint32_t scope = 0;
};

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

int no_provider() {
    errno = ENOSYS;
    return EAI_SYSTEM;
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
    if (hint.ai_flags & AI_ADDRCONFIG)
        return no_provider();
    uint32_t port = 0;
    if (service && !number(service, 65535, port))
        return (hint.ai_flags & AI_NUMERICSERV) ? EAI_NONAME : EAI_SERVICE;
    Address addresses[2]{};
    unsigned count = 0;
    if (!node) {
        if (hint.ai_family != AF_INET) {
            auto& address = addresses[count++];
            address.family = AF_INET6;
            if (!(hint.ai_flags & AI_PASSIVE))
                address.bytes[15] = 1;
        }
        if (hint.ai_family != AF_INET6) {
            auto& address = addresses[count++];
            address.family = AF_INET;
            if (!(hint.ai_flags & AI_PASSIVE)) {
                address.bytes[0] = 127;
                address.bytes[3] = 1;
            }
        }
    } else {
        auto& address = addresses[0];
        if (parse(node, address))
            return (hint.ai_flags & AI_NUMERICHOST) ? EAI_NONAME : no_provider();
        count = 1;
        if (hint.ai_family == AF_INET6 && address.family == AF_INET &&
            (hint.ai_flags & AI_V4MAPPED)) {
            memmove(address.bytes + 12, address.bytes, 4);
            memset(address.bytes, 0, 10);
            address.bytes[10] = address.bytes[11] = 255;
            address.family = AF_INET6;
        }
        if (hint.ai_family != AF_UNSPEC && hint.ai_family != address.family)
            return EAI_NONAME;
    }
    addrinfo* first = nullptr;
    addrinfo** tail = &first;
    for (unsigned i = 0; i < count; ++i)
        for (int type = SOCK_STREAM; type <= SOCK_DGRAM; ++type) {
            const int protocol = type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
            if ((hint.ai_socktype && hint.ai_socktype != type) ||
                (hint.ai_protocol && hint.ai_protocol != protocol))
                continue;
            auto* entry = static_cast<Result*>(calloc(1, sizeof(Result)));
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
                value.sin_port = htons(uint16_t(port));
                memcpy(&value.sin_addr, addresses[i].bytes, 4);
                memcpy(&entry->address, &value, sizeof(value));
                entry->info.ai_addrlen = sizeof(value);
            } else {
                sockaddr_in6 value{};
                value.sin6_family = AF_INET6;
                value.sin6_port = htons(uint16_t(port));
                memcpy(&value.sin6_addr, addresses[i].bytes, 16);
                value.sin6_scope_id = addresses[i].scope;
                memcpy(&entry->address, &value, sizeof(value));
                entry->info.ai_addrlen = sizeof(value);
            }
            if (!first && node && (hint.ai_flags & AI_CANONNAME)) {
                format(addresses[i], entry->canonical, sizeof(entry->canonical));
                entry->info.ai_canonname = entry->canonical;
            }
            *tail = &entry->info;
            tail = &entry->info.ai_next;
        }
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
    // Explicit numeric output bypasses reverse lookup, including NI_NAMEREQD.
    if (want_host && (flags & NI_NAMEREQD) && !(flags & NI_NUMERICHOST))
        return no_provider();
    char numeric_host[INET6_ADDRSTRLEN + 11], numeric_service[11];
    format(value, numeric_host, sizeof(numeric_host));
    decimal(numeric_service, port);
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
