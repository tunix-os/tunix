#include <tunix/kernel_log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <time.h>

namespace {
struct Entry {
    tunix_log_record record;
    uint64_t ordinal;
};

uint64_t now() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value))
        return 0;
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int compare(const void* left, const void* right) {
    const auto& a = *static_cast<const Entry*>(left);
    const auto& b = *static_cast<const Entry*>(right);
    const bool at = a.record.flags & TU_LOG_TIMESTAMP, bt = b.record.flags & TU_LOG_TIMESTAMP;
    // Unknown timestamps and loss notices come first. Do not fabricate a time
    // for them; mixing per-ring exceptions into this comparator would create
    // a non-transitive sort order when clock observations disagree.
    if (at != bt)
        return at ? 1 : -1;
    if (at && a.record.timestamp_ns != b.record.timestamp_ns)
        return a.record.timestamp_ns < b.record.timestamp_ns ? -1 : 1;
    if (a.record.ring != b.record.ring)
        return a.record.ring < b.record.ring ? -1 : 1;
    if (a.record.sequence != b.record.sequence)
        return a.record.sequence < b.record.sequence ? -1 : 1;
    return a.ordinal == b.ordinal ? 0 : a.ordinal < b.ordinal ? -1 : 1;
}

void escaped(const char* text, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c >= 32 && c < 127 && c != '\\')
            putchar(c);
        else if (c == '\\')
            fputs("\\\\", stdout);
        else if (c == '\n')
            fputs("\\n", stdout);
        else if (c == '\t')
            fputs("\\t", stdout);
        else if (c == '\r')
            fputs("\\r", stdout);
        else
            printf("\\x%02x", unsigned(c));
    }
}

bool valid(const tunix_log_record& r) {
    return r.version == TU_LOG_VERSION && r.bytes == sizeof(r) && !r.reserved && r.ring <= 32 &&
           r.component_bytes <= sizeof(r.component) && r.text_bytes <= sizeof(r.text) &&
           r.level <= 4 &&
           !(r.flags & ~(TU_LOG_TIMESTAMP | TU_LOG_TRUNCATED | TU_LOG_LOSS | TU_LOG_EARLY));
}

void emit(Entry* entries, unsigned count, uint64_t& watermark) {
    qsort(entries, count, sizeof(*entries), compare);
    constexpr const char* levels[]{"error", "warn", "info", "debug", "trace"};
    for (unsigned i = 0; i < count; ++i) {
        const auto& r = entries[i].record;
        if (r.flags & TU_LOG_LOSS) {
            printf("[lost %llu records ring=%u next-sequence=%llu]\n", (unsigned long long)r.lost,
                   r.ring, (unsigned long long)r.sequence);
            continue;
        }
        if (r.flags & TU_LOG_TIMESTAMP) {
            printf("[%llu.%06llu]%s ", (unsigned long long)(r.timestamp_ns / 1000000000),
                   (unsigned long long)((r.timestamp_ns / 1000) % 1000000),
                   r.timestamp_ns < watermark ? " [late]" : "");
            if (r.timestamp_ns > watermark)
                watermark = r.timestamp_ns;
        } else
            fputs("[time unknown] ", stdout);
        printf("cpu=%u [%s] ", r.cpu, levels[r.level]);
        escaped(r.component, r.component_bytes);
        fputs(": ", stdout);
        escaped(r.text, r.text_bytes);
        if (r.flags & TU_LOG_TRUNCATED)
            fputs(" [truncated]", stdout);
        putchar('\n');
    }
    fflush(stdout);
}
}

int kernel_log_main(int argc, char** argv) {
    bool follow = false;
    if (argc == 2 && (!strcmp(argv[1], "-w") || !strcmp(argv[1], "--follow")))
        follow = true;
    else if (argc != 1) {
        fputs("usage: dmesg [-w|--follow]\n", stderr);
        return 2;
    }
    const int fd = tunix_log_open(follow ? TU_LOG_FOLLOW | TU_LOG_NONBLOCK : 0);
    if (fd < 0) {
        perror("dmesg");
        return 1;
    }
    const unsigned capacity = follow ? 256 : 8192;
    auto* entries = static_cast<Entry*>(malloc(capacity * sizeof(Entry)));
    if (!entries) {
        close(fd);
        perror("dmesg buffer");
        return 1;
    }

    struct Cleanup {
        int fd;
        void* memory;

        ~Cleanup() {
            close(fd);
            free(memory);
        }
    } cleanup{fd, entries};

    unsigned count = 0;
    uint64_t ordinal = 0, watermark = 0, started = 0;
    constexpr uint64_t reorder_ns = 10000000;
    for (;;) {
        tunix_log_record record{};
        const auto size = read(fd, &record, sizeof(record));
        if (size == 0) {
            emit(entries, count, watermark);
            return ferror(stdout) ? 1 : 0;
        }
        if (size > 0) {
            if (size != sizeof(record) || !valid(record)) {
                fputs("dmesg: invalid native log record\n", stderr);
                return 1;
            }
            if (count == capacity) {
                if (!follow) {
                    fputs("dmesg: snapshot capacity exceeded\n", stderr);
                    return 1;
                }
                emit(entries, count, watermark);
                count = 0;
            }
            if (!count)
                started = now();
            entries[count++] = {record, ordinal++};
            if (follow && (count == capacity || now() - started >= reorder_ns)) {
                emit(entries, count, watermark);
                count = 0;
                if (ferror(stdout))
                    return 1;
            }
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN || !follow) {
            perror("dmesg read");
            return 1;
        }
        int timeout = -1;
        if (count) {
            const auto elapsed = now() - started;
            if (elapsed >= reorder_ns) {
                emit(entries, count, watermark);
                count = 0;
            } else
                timeout = int((reorder_ns - elapsed + 999999) / 1000000);
        }
        if (ferror(stdout))
            return 1;
        pollfd event{fd, POLLIN, 0};
        if (poll(&event, 1, timeout) < 0 && errno != EINTR) {
            perror("dmesg poll");
            return 1;
        }
        if (event.revents & (POLLERR | POLLNVAL)) {
            fputs("dmesg: log access lost\n", stderr);
            return 1;
        }
    }
}
