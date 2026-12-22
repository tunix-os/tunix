// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Small streaming HTTP/1.x client. Framing follows RFC 9112 sections 6 and 7;
// unsupported encodings, ambiguous lengths and incomplete bodies fail closed.
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>

namespace {
volatile sig_atomic_t interrupted;

struct Metrics {
    bool enabled = false;
    uint64_t reads = 0, writes = 0, read_ns = 0, write_ns = 0, sync_ns = 0;
} metrics;

uint64_t stamp() {
    if (!metrics.enabled)
        return 0;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

void interrupt(int) {
    interrupted = 1;
}

bool number(const char* value, uint64_t& result, unsigned base = 10) {
    if (!*value)
        return false;
    uint64_t n = 0;
    for (; *value; ++value) {
        unsigned digit = *value >= '0' && *value <= '9'   ? *value - '0'
                         : *value >= 'a' && *value <= 'f' ? *value - 'a' + 10
                         : *value >= 'A' && *value <= 'F' ? *value - 'A' + 10
                                                          : base;
        if (digit >= base || n > (UINT64_MAX - digit) / base)
            return false;
        n = n * base + digit;
    }
    result = n;
    return true;
}

bool equal(const char* a, const char* b) {
    for (; *a && *b; ++a, ++b) {
        const auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; };
        if (lower(*a) != lower(*b))
            return false;
    }
    return *a == *b;
}

/** Bounded URL parser: no credentials, fragments or URL escaping.
 * Keep the original authority (including port) for the HTTP Host field. */
struct Url {
    char authority[256]{}, host[256]{}, target[4096]{};
    unsigned port = 80;
    bool literal6{};

    bool parse(const char* value) {
        if (strncmp(value, "http://", 7))
            return false;
        value += 7;
        const auto n = strcspn(value, "/?#");
        if (!n || n >= sizeof(authority))
            return false;
        memcpy(authority, value, n);
        const char* port_text = nullptr;
        if (*value == '[') {
            const char* close = static_cast<const char*>(memchr(value, ']', n));
            if (!close || close == value + 1 || (close != value + n - 1 && close[1] != ':'))
                return false;
            const auto length = size_t(close - value - 1);
            memcpy(host, value + 1, length);
            in6_addr address;
            if (inet_pton(AF_INET6, host, &address) != 1)
                return false;
            literal6 = true;
            if (close != value + n - 1)
                port_text = close + 2;
        } else {
            memcpy(host, value, n);
            for (const char* p = authority; *p; ++p)
                if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                      (*p >= '0' && *p <= '9') || *p == '-' || *p == '.' || *p == ':'))
                    return false;
            if (char* colon = strchr(host, ':')) {
                *colon = 0;
                port_text = value + (colon - host) + 1;
            }
        }
        if (port_text) {
            char text[6]{};
            const auto length = size_t(value + n - port_text);
            if (!length || length >= sizeof(text))
                return false;
            memcpy(text, port_text, length);
            uint64_t parsed;
            if (!number(text, parsed) || !parsed || parsed > 65535)
                return false;
            port = unsigned(parsed);
        }
        if (!*host)
            return false;
        value += n;
        if (*value == '#')
            return false;
        const bool slash = *value != '/';
        if (strlen(value) + slash >= sizeof(target))
            return false;
        if (slash)
            target[0] = '/';
        strcpy(target + slash, value);
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(target); *p; ++p)
            if (*p <= 32 || *p >= 127 || *p == '#')
                return false;
        return true;
    }
};

/** One socket read buffer, independent of object size. Lines require CRLF and
 * reject embedded NUL/control bytes, so C-string parsing cannot hide framing. */
struct Reader {
    int fd;
    static constexpr size_t capacity = 32768;
    unsigned char* bytes;

    explicit Reader(int descriptor)
        : fd(descriptor), bytes(static_cast<unsigned char*>(malloc(capacity))) {}

    ~Reader() {
        free(bytes);
    }

    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    size_t at = 0, end = 0;
    const char* error = nullptr;

    int fill() {
        if (!bytes) {
            error = "out of memory";
            return -1;
        }
        if (at != end)
            return 1;
        if (interrupted) {
            error = "interrupted";
            return -1;
        }
        ssize_t got;
        const auto begin = stamp();
        do {
            got = recv(fd, bytes, capacity, 0);
        } while (got < 0 && errno == EINTR && !interrupted);
        metrics.read_ns += stamp() - begin;
        ++metrics.reads;
        if (got < 0) {
            error = "socket read failed or timed out";
            return -1;
        }
        at = 0;
        end = size_t(got);
        return got ? 1 : 0;
    }

    bool line(char* out, size_t capacity, size_t& budget) {
        size_t size = 0;
        for (;;) {
            if (!budget || fill() != 1) {
                if (!error)
                    error = "truncated or oversized HTTP metadata";
                return false;
            }
            --budget;
            const unsigned char c = bytes[at++];
            if (c == '\r') {
                if (!budget || fill() != 1 || bytes[at++] != '\n') {
                    error = "invalid HTTP line ending";
                    return false;
                }
                --budget;
                out[size] = 0;
                return true;
            }
            if ((c < 32 && c != '\t') || c == 127 || size + 1 >= capacity) {
                error = "invalid or oversized HTTP line";
                return false;
            }
            out[size++] = char(c);
        }
    }
};

char* field(char* line) {
    char* colon = strchr(line, ':');
    if (!colon || colon == line)
        return nullptr;
    for (char* p = line; p != colon; ++p) {
        const unsigned char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              strchr("!#$%&'*+-.^_`|~", c)))
            return nullptr;
    }
    *colon++ = 0;
    while (*colon == ' ' || *colon == '\t')
        ++colon;
    char* end = colon + strlen(colon);
    while (end != colon && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = 0;
    return colon;
}

struct Response {
    unsigned status = 0;
    bool length_known = false, chunked = false;
    uint64_t length = 0;
    char location[4096]{};

    bool parse(Reader& input) {
        char line[8192];
        size_t budget = 65536;
        for (unsigned interim = 0; interim < 9; ++interim) {
            *this = {};
            if (!input.line(line, sizeof(line), budget))
                return false;
            if (strlen(line) < 13 ||
                (strncmp(line, "HTTP/1.0 ", 9) && strncmp(line, "HTTP/1.1 ", 9)) || line[9] < '1' ||
                line[9] > '5' || line[10] < '0' || line[10] > '9' || line[11] < '0' ||
                line[11] > '9' || line[12] != ' ')
                return false;
            status = unsigned(line[9] - '0') * 100 + unsigned(line[10] - '0') * 10 +
                     unsigned(line[11] - '0');
            for (;;) {
                if (!input.line(line, sizeof(line), budget))
                    return false;
                if (!*line)
                    break;
                char* value = field(line);
                if (!value)
                    return false;
                if (equal(line, "content-length")) {
                    uint64_t n;
                    if (length_known || !number(value, n) || n > INT64_MAX)
                        return false;
                    length_known = true;
                    length = n;
                } else if (equal(line, "transfer-encoding")) {
                    if (chunked || !equal(value, "chunked"))
                        return false;
                    chunked = true;
                } else if (equal(line, "content-encoding")) {
                    if (!equal(value, "identity"))
                        return false;
                } else if (equal(line, "location")) {
                    if (strlen(value) >= sizeof(location))
                        return false;
                    strcpy(location, value);
                }
            }
            if (chunked && length_known)
                return false;
            if (status >= 200)
                return true;
            if (status == 101 || chunked || length_known)
                return false;
        }
        return false;
    }
};

bool write_all(int fd, const void* buffer, size_t size, bool socket) {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    while (size && !interrupted) {
        const auto begin = socket ? 0 : stamp();
        const auto done = socket ? send(fd, bytes, size, MSG_NOSIGNAL) : write(fd, bytes, size);
        if (!socket) {
            metrics.write_ns += stamp() - begin;
            ++metrics.writes;
        }
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0)
            return false;
        bytes += done;
        size -= size_t(done);
    }
    return !interrupted;
}

/** Bound output batching independently of socket receive size. A negative FD
 * is an explicit diagnostic discard sink, never an implicit error fallback. */
struct Sink {
    int fd;
    size_t capacity, used = 0;
    unsigned char* buffer;

    Sink(int descriptor, size_t size)
        : fd(descriptor), capacity(size),
          buffer(size && descriptor >= 0 ? static_cast<unsigned char*>(malloc(size)) : nullptr) {}

    ~Sink() {
        free(buffer);
    }

    bool ready() const {
        return fd < 0 || !capacity || buffer;
    }

    bool flush() {
        if (used && !write_all(fd, buffer, used, false))
            return false;
        used = 0;
        return true;
    }

    bool append(const unsigned char* data, size_t size) {
        if (fd < 0)
            return !interrupted;
        if (!capacity)
            return write_all(fd, data, size, false);
        while (size) {
            const auto count = size < capacity - used ? size : capacity - used;
            memcpy(buffer + used, data, count);
            used += count;
            data += count;
            size -= count;
            if (used == capacity && !flush())
                return false;
        }
        return true;
    }
};

/** Copy exactly a declared length, or to orderly EOF for close-delimited bodies.
 * Never buffer the complete file; use 64-bit counters for multi-gigabyte ISOs. */
bool body(Reader& input, Sink& output, uint64_t size, bool until_eof, uint64_t& total) {
    while (until_eof || size) {
        const int ready = input.fill();
        if (!ready && until_eof)
            return true;
        if (ready != 1) {
            if (!input.error)
                input.error = "truncated HTTP body";
            return false;
        }
        size_t count = input.end - input.at;
        if (!until_eof && size < count)
            count = size_t(size);
        if (total > uint64_t(INT64_MAX) - count) {
            input.error = "file size overflow";
            return false;
        }
        if (!output.append(input.bytes + input.at, count)) {
            input.error = "output write failed";
            return false;
        }
        input.at += count;
        const auto previous = total;
        total += count;
        if (total / (16 * 1024 * 1024) != previous / (16 * 1024 * 1024))
            fprintf(stderr, "httpget: received %llu MiB\n",
                    (unsigned long long)(total / (1024 * 1024)));
        if (!until_eof)
            size -= count;
    }
    return true;
}

bool chunks(Reader& input, Sink& output, uint64_t& total) {
    char line[8192];
    for (;;) {
        size_t budget = sizeof(line);
        if (!input.line(line, sizeof(line), budget))
            return false;
        char* extension = strchr(line, ';');
        if (extension)
            *extension = 0; // Extensions are bounded opaque metadata.
        uint64_t size;
        if (!number(line, size, 16) || size > INT64_MAX) {
            input.error = "invalid HTTP chunk size";
            return false;
        }
        if (!size) {
            budget = 65536;
            for (;;) {
                if (!input.line(line, sizeof(line), budget))
                    return false;
                if (!*line)
                    return true;
                if (!field(line) || equal(line, "content-length") ||
                    equal(line, "transfer-encoding")) {
                    input.error = "invalid HTTP trailer";
                    return false;
                }
            }
        }
        if (!body(input, output, size, false, total))
            return false;
        budget = 2;
        if (!input.line(line, sizeof(line), budget) || *line) {
            input.error = "missing chunk terminator";
            return false;
        }
    }
}
}

int httpget_main(int argc, char** argv) {
    const char* output = nullptr;
    const char* address = nullptr;
    int family = AF_UNSPEC;
    const char* url_text = nullptr;
    // Coalesce small direct-socket receives into aligned filesystem writes.
    uint64_t timeout = 30, write_buffer = 65536;
    bool discard = false;
    metrics = {};
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--stats")) {
            metrics.enabled = true;
            continue;
        }
        if (!strcmp(argv[i], "--discard")) {
            discard = true;
            continue;
        }
        if (!strcmp(argv[i], "--help")) {
            puts(
                "usage: httpget [-4|-6] [-o FILE] [--address IP] [--timeout SECONDS] http://HOST[:PORT]/PATH");
            puts("Diagnostics: --stats --discard --write-buffer BYTES (0..1048576; default 65536)");
            puts(
                "Hostnames resolve automatically. --address overrides DNS with a numeric IPv4/IPv6 address.");
            puts("Plain HTTP only. No redirects, resume, authentication or decompression.");
            return 0;
        }
        if (!strcmp(argv[i], "-4") || !strcmp(argv[i], "-6")) {
            family = argv[i][1] == '4' ? AF_INET : AF_INET6;
            continue;
        }
        if ((!strcmp(argv[i], "-o") || !strcmp(argv[i], "--address") ||
             !strcmp(argv[i], "--timeout") || !strcmp(argv[i], "--write-buffer")) &&
            i + 1 < argc) {
            const char* option = argv[i++];
            if (!strcmp(option, "-o"))
                output = argv[i];
            else if (!strcmp(option, "--address"))
                address = argv[i];
            else if (!strcmp(option, "--write-buffer")) {
                if (!number(argv[i], write_buffer) || write_buffer > 1048576) {
                    fputs("httpget: write buffer must be 0..1048576 bytes\n", stderr);
                    return 2;
                }
            } else if (!number(argv[i], timeout) || !timeout || timeout > 3600) {
                fputs("httpget: timeout must be 1..3600 seconds\n", stderr);
                return 2;
            }
        } else if (argv[i][0] == '-' || url_text) {
            fputs("httpget: invalid arguments; use --help\n", stderr);
            return 2;
        } else
            url_text = argv[i];
    }
    Url url;
    if (!url_text || !url.parse(url_text)) {
        fputs("httpget: expected an ASCII http://HOST[:PORT]/PATH URL\n", stderr);
        return 2;
    }

    struct Resolution {
        addrinfo* list{};

        ~Resolution() {
            freeaddrinfo(list);
        }
    } resolved;

    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | (address || url.literal6 ? AI_NUMERICHOST : AI_ADDRCONFIG);
    char port_text[6];
    snprintf(port_text, sizeof(port_text), "%u", url.port);
    const int lookup = getaddrinfo(address ? address : url.host, port_text, &hints, &resolved.list);
    if (lookup) {
        if (lookup == EAI_SYSTEM)
            perror("httpget: lookup");
        else
            fprintf(stderr, "httpget: %s: %s\n", address ? address : url.host,
                    gai_strerror(lookup));
        return 1;
    }
    char filename[4096];
    if (!output) {
        strcpy(filename, url.target);
        if (char* query = strchr(filename, '?'))
            *query = 0;
        output = strrchr(filename, '/') + 1;
        if (!*output)
            output = "index.html";
        if (!strcmp(output, ".") || !strcmp(output, "..")) {
            fputs("httpget: specify -o FILE\n", stderr);
            return 2;
        }
    }
    char temporary[4096];
    if (!*output ||
        snprintf(temporary, sizeof(temporary), "%s.part", output) >= int(sizeof(temporary))) {
        fputs("httpget: invalid output path\n", stderr);
        return 2;
    }
    interrupted = 0;
    const auto old_int = signal(SIGINT, interrupt), old_term = signal(SIGTERM, interrupt);
    int socket_fd = -1, file = -1;
    bool created = false, success = false;
    const char* error = nullptr;
    uint64_t total = 0;
    const auto started = stamp();
    do {
        const timeval interval{time_t(timeout), 0};
        for (auto* peer = resolved.list; peer; peer = peer->ai_next) {
            socket_fd = socket(peer->ai_family, peer->ai_socktype, peer->ai_protocol);
            if (socket_fd < 0) {
                error = "socket creation";
                break;
            }
            if (setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &interval, sizeof(interval)) ||
                setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &interval, sizeof(interval))) {
                error = "socket timeout setup";
                break;
            }
            fprintf(stderr, "httpget: connecting to %s:%u\n", address ? address : url.host,
                    url.port);
            if (!connect(socket_fd, peer->ai_addr, peer->ai_addrlen)) {
                error = nullptr;
                break;
            }
            error = "connect";
            close(socket_fd);
            socket_fd = -1;
        }
        if (socket_fd < 0 || error)
            break;
        char request[4608];
        const int count = snprintf(
            request, sizeof(request),
            "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: tunix-httpget/1\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
            url.target, url.authority);
        if (count < 0 || count >= int(sizeof(request)) ||
            !write_all(socket_fd, request, size_t(count), true)) {
            error = "request write";
            break;
        }
        Reader reader{socket_fd};
        Response response;
        if (!response.parse(reader)) {
            error = reader.error ? reader.error : "unsupported or malformed HTTP response";
            break;
        }
        if (response.status != 200) {
            fprintf(stderr, "httpget: HTTP %u%s%s\n", response.status,
                    *response.location ? "; Location: " : "", response.location);
            error = "expected HTTP 200; redirects are not followed";
            break;
        }
        file = discard ? -1 : open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (!discard && file < 0) {
            error = "create output .part file (existing files are not reused)";
            break;
        }
        created = !discard;
        Sink sink(file, size_t(write_buffer));
        if (!sink.ready()) {
            error = "output buffer allocation";
            break;
        }
        if (discard)
            fputs("httpget: downloading without saving\n", stderr);
        else
            fprintf(stderr, "httpget: downloading to %s\n", output);
        if (!(response.chunked
                  ? chunks(reader, sink, total)
                  : body(reader, sink, response.length, !response.length_known, total))) {
            error = reader.error;
            break;
        }
        if (!sink.flush()) {
            error = "output write";
            break;
        }
        if (discard) {
            success = true;
            break;
        }
        const auto sync_begin = stamp();
        const auto synced = fsync(file);
        metrics.sync_ns += stamp() - sync_begin;
        if (synced) {
            error = "output flush";
            break;
        }
        const int closed = close(file);
        file = -1;
        if (closed) {
            error = "output close";
            break;
        }
        if (interrupted || rename(temporary, output)) {
            error = "publish output";
            break;
        }
        success = true;
    } while (false);
    const int saved_errno = errno;
    const auto elapsed = stamp() - started;
    if (file >= 0)
        close(file);
    if (socket_fd >= 0)
        close(socket_fd);
    if (created && !success)
        unlink(temporary);
    signal(SIGINT, old_int);
    signal(SIGTERM, old_term);
    if (metrics.enabled)
        fprintf(
            stderr,
            "httpget-stats bytes=%llu elapsed_ns=%llu recv_calls=%llu recv_ns=%llu write_calls=%llu write_ns=%llu fsync_ns=%llu buffer=%llu discard=%u\n",
            (unsigned long long)total, (unsigned long long)elapsed,
            (unsigned long long)metrics.reads, (unsigned long long)metrics.read_ns,
            (unsigned long long)metrics.writes, (unsigned long long)metrics.write_ns,
            (unsigned long long)metrics.sync_ns, (unsigned long long)write_buffer,
            unsigned(discard));
    if (!success) {
        fprintf(stderr, "httpget: %s (errno=%d); download incomplete\n",
                error ? error : "interrupted", saved_errno);
        return 1;
    }
    if (discard)
        fprintf(stderr, "httpget: discarded %llu bytes\n", (unsigned long long)total);
    else
        fprintf(stderr, "httpget: saved %llu bytes to %s\n", (unsigned long long)total, output);
    return 0;
}

#ifdef HTTPGET_STANDALONE
int main(int argc, char** argv) {
    return httpget_main(argc, argv);
}
#endif
