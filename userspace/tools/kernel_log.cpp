#include <tunix/kernel_log.h>
#include <tunix/log_style.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <fcntl.h>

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

void escaped(FILE* output, const char* text, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c >= 32 && c < 127 && c != '\\')
            fputc(c, output);
        else if (c == '\\')
            fputs("\\\\", output);
        else if (c == '\n')
            fputs("\\n", output);
        else if (c == '\t')
            fputs("\\t", output);
        else if (c == '\r')
            fputs("\\r", output);
        else
            fprintf(output, "\\x%02x", unsigned(c));
    }
}

bool valid(const tunix_log_record& r) {
    return r.version == TU_LOG_VERSION && r.bytes == sizeof(r) && !r.reserved && r.ring <= 32 &&
           r.component_bytes <= sizeof(r.component) && r.text_bytes <= sizeof(r.text) &&
           r.level <= 4 &&
           !(r.flags & ~(TU_LOG_TIMESTAMP | TU_LOG_TRUNCATED | TU_LOG_LOSS | TU_LOG_EARLY));
}

bool emit(Entry* entries, unsigned count, uint64_t& watermark, FILE* output, bool recording, bool color = false) {
    qsort(entries, count, sizeof(*entries), compare);
    for (unsigned i = 0; i < count; ++i) {
        // The worst escaped native record fits within 2048 bytes. Stop before
        // exceeding the file budget; never truncate or recycle another boot log.
        if (recording) {
            const auto offset = ftello(output);
            if (offset < 0)
                return false;
            if (offset > 4 * 1024 * 1024 - 2048) {
                fputs("[recording stopped: 4 MiB limit]\n", output);
                fflush(output);
                fsync(fileno(output));
                return false;
            }
        }
        const auto& r = entries[i].record;
        if (r.flags & TU_LOG_LOSS) {
            fprintf(output, "[lost %llu records ring=%u next-sequence=%llu]\n", (unsigned long long)r.lost,
                   r.ring, (unsigned long long)r.sequence);
            continue;
        }
        if (r.flags & TU_LOG_TIMESTAMP) {
            fprintf(output, "[%llu.%06llu]%s ", (unsigned long long)(r.timestamp_ns / 1000000000),
                   (unsigned long long)((r.timestamp_ns / 1000) % 1000000),
                   r.timestamp_ns < watermark ? " [late]" : "");
            if (r.timestamp_ns > watermark)
                watermark = r.timestamp_ns;
        } else if (r.flags & TU_LOG_EARLY)
            fputs("[0.000000] ", output); // Display convention; timestamp validity/order stay unchanged.
        else
            fputs("[time unknown] ", output);
        const auto& style = tunix::log_style::levels[r.level];
        fprintf(output, "cpu=%u %s%s%s ", r.cpu, color ? style.sgr : "", style.tag,
                color ? "\033[0m" : "");
        escaped(output, r.component, r.component_bytes);
        fputs(": ", output);
        escaped(output, r.text, r.text_bytes);
        if (r.flags & TU_LOG_TRUNCATED)
            fputs(" [truncated]", output);
        fputc('\n', output);
    }
    if (fflush(output) || ferror(output))
        return false;
    // Run only in this userspace collector, never in the kernel log producer.
    // Persist every emitted batch, including a final USB-containment record.
    return !recording || !count || fsync(fileno(output)) == 0;
}
}

int kernel_log_main(int argc, char** argv) {
    bool follow = false;
    const char* destination = nullptr;
    enum class Color { automatic, always, never };
    Color coloring = Color::automatic;
    for (int i = 1; i < argc; ++i) {
        if ((!strcmp(argv[i], "-w") || !strcmp(argv[i], "--follow")) && !follow)
            follow = true;
        else if (!strcmp(argv[i], "--record") && !follow && i + 1 < argc) {
            follow = true;
            destination = argv[++i];
        } else if (!strcmp(argv[i], "--color") || !strcmp(argv[i], "--color=always"))
            coloring = Color::always;
        else if (!strcmp(argv[i], "--color=auto"))
            coloring = Color::automatic;
        else if (!strcmp(argv[i], "--color=never"))
            coloring = Color::never;
        else {
            fputs("usage: dmesg [-w|--follow | --record FILE] [--color=auto|always|never]\n", stderr);
            return 2;
        }
    }
    // Persisted diagnostics remain plain text. Pipelines may request SGR tags
    // explicitly (e.g. dmesg --color=always | less -R); ordinary redirection is plain.
    const bool color = !destination && (coloring == Color::always ||
                                       (coloring == Color::automatic && isatty(STDOUT_FILENO)));
    const int fd = tunix_log_open(follow ? TU_LOG_FOLLOW | TU_LOG_NONBLOCK : 0);
    if (fd < 0) {
        perror("dmesg");
        return 1;
    }
    FILE* output = stdout;
    if (destination) {
        const int disk = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (disk < 0) {
            close(fd);
            perror("dmesg record open");
            return 1;
        }
        output = fdopen(disk, "w");
        if (!output) {
            close(disk);
            close(fd);
            perror("dmesg record stream");
            return 1;
        }
    }
    struct OutputCleanup {
        FILE* stream;
        bool owned;
        ~OutputCleanup() { if (owned) fclose(stream); }
    } output_cleanup{output, destination != nullptr};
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
            return emit(entries, count, watermark, output, destination != nullptr, color) ? 0 : 1;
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
                if (!emit(entries, count, watermark, output, destination != nullptr, color)) {
                    fputs("dmesg: recording/output stopped (limit or I/O error)\n", stderr);
                    return 1;
                }
                count = 0;
            }
            if (!count)
                started = now();
            entries[count++] = {record, ordinal++};
            if (follow && (count == capacity || now() - started >= reorder_ns)) {
                if (!emit(entries, count, watermark, output, destination != nullptr, color)) {
                    fputs("dmesg: recording/output stopped (limit or I/O error)\n", stderr);
                    return 1;
                }
                count = 0;
                if (ferror(output))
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
                if (!emit(entries, count, watermark, output, destination != nullptr, color)) {
                    fputs("dmesg: recording/output stopped (limit or I/O error)\n", stderr);
                    return 1;
                }
                count = 0;
            } else
                timeout = int((reorder_ns - elapsed + 999999) / 1000000);
        }
        if (ferror(output))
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
