// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
#include <sys/wait.h>
#include <signal.h>
#include <getopt.h>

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
    return r.version == TU_LOG_VERSION && r.bytes == sizeof(r) && !r.reserved &&
           r.component_bytes <= sizeof(r.component) && r.text_bytes <= sizeof(r.text) &&
           r.level <= 4 &&
           !(r.flags & ~(TU_LOG_TIMESTAMP | TU_LOG_TRUNCATED | TU_LOG_LOSS | TU_LOG_EARLY));
}

struct HumanTime {
    timespec wall{}, monotonic{};
    uint64_t minute = UINT64_MAX;
    uint64_t previous{};

    explicit HumanTime(bool enabled) {
        if (enabled &&
            (clock_gettime(CLOCK_REALTIME, &wall) || clock_gettime(CLOCK_MONOTONIC, &monotonic)))
            wall = {};
    }

    bool print(FILE* output, uint64_t timestamp) {
        if (!wall.tv_sec)
            return false;
        time_t absolute = wall.tv_sec - monotonic.tv_sec + time_t(timestamp / 1000000000);
        const auto fraction = wall.tv_nsec - monotonic.tv_nsec + long(timestamp % 1000000000);
        if (fraction < 0)
            --absolute;
        else if (fraction >= 1000000000)
            ++absolute;
        tm calendar{};
        char label[32];
        if (absolute < 0 || !localtime_r(&absolute, &calendar) ||
            !strftime(label, sizeof(label), "%b%d %H:%M", &calendar))
            return false;
        if (minute != uint64_t(absolute) / 60) {
            minute = uint64_t(absolute) / 60;
            fprintf(output, "[%s] ", label);
        } else {
            const auto difference =
                timestamp >= previous ? timestamp - previous : previous - timestamp;
            fprintf(output, "[%c%llu.%06llu] ", timestamp >= previous ? '+' : '-',
                    (unsigned long long)(difference / 1000000000),
                    (unsigned long long)(difference / 1000 % 1000000));
        }
        previous = timestamp;
        return true;
    }
};

// less reads the pipe and takes keyboard input from the controlling terminal.
struct Pager {
    FILE* output = nullptr;
    pid_t pid = -1;
    struct sigaction previous{};
    bool ignored_pipe = false, color_supported = false;

    bool open(bool color) {
        color_supported = access("/usr/bin/less", X_OK) == 0;
        const char* program = color_supported ? "/usr/bin/less" : "/bin/less";
        if (access(program, X_OK))
            return false;
        int ends[2];
        if (pipe2(ends, O_CLOEXEC))
            return false;
        output = fdopen(ends[1], "w");
        if (!output) {
            close(ends[0]);
            close(ends[1]);
            return false;
        }
        pid = fork();
        if (!pid) {
            close(ends[1]);
            if (ends[0] == STDIN_FILENO) {
                if (fcntl(STDIN_FILENO, F_SETFD, 0) < 0)
                    _exit(126);
            } else {
                if (dup2(ends[0], STDIN_FILENO) < 0)
                    _exit(126);
                close(ends[0]);
            }
            execl(program, "less", color_supported && color ? "-R" : (char*)nullptr,
                  (char*)nullptr);
            perror("dmesg pager");
            _exit(126);
        }
        close(ends[0]);
        if (pid < 0) {
            fclose(output);
            output = nullptr;
            return false;
        }
        struct sigaction ignore{};
        ignore.sa_handler = SIG_IGN;
        ignored_pipe = !sigaction(SIGPIPE, &ignore, &previous);
        return true;
    }

    int finish(int result, int error) {
        if (pid <= 0)
            return result;
        fclose(output);
        if (ignored_pipe)
            sigaction(SIGPIPE, &previous, nullptr);
        int status;
        pid_t child;
        do {
            child = waitpid(pid, &status, 0);
        } while (child < 0 && errno == EINTR);
        if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
            return 1;
        return result && error != EPIPE ? result : 0;
    }
};

bool emit(Entry* entries, size_t count, uint64_t& watermark, FILE* output, bool recording,
          bool color, HumanTime* human) {
    qsort(entries, count, sizeof(*entries), compare);
    for (size_t i = 0; i < count; ++i) {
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
            fprintf(output, "[lost %llu records ring=%u next-sequence=%llu]\n",
                    (unsigned long long)r.lost, r.ring, (unsigned long long)r.sequence);
            continue;
        }
        if (r.flags & TU_LOG_TIMESTAMP) {
            if (!human || !human->print(output, r.timestamp_ns))
                fprintf(output, "[%llu.%06llu] ", (unsigned long long)(r.timestamp_ns / 1000000000),
                        (unsigned long long)((r.timestamp_ns / 1000) % 1000000));
            if (r.timestamp_ns < watermark)
                fputs("[late] ", output);
            if (r.timestamp_ns > watermark)
                watermark = r.timestamp_ns;
        } else if (r.flags & TU_LOG_EARLY)
            fputs("[0.000000] ",
                  output); // Display convention; timestamp validity/order stay unchanged.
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

int dump(bool follow, const char* destination, FILE* output, bool color, HumanTime* human) {
    const int fd = tunix_log_open(follow ? TU_LOG_FOLLOW | TU_LOG_NONBLOCK : 0);
    if (fd < 0) {
        perror("dmesg");
        return 1;
    }
    if (destination) {
        const int disk =
            open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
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

        ~OutputCleanup() {
            if (owned)
                fclose(stream);
        }
    } output_cleanup{output, destination != nullptr};

    size_t capacity = 256;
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

    size_t count = 0;
    uint64_t ordinal = 0, watermark = 0, started = 0;
    constexpr uint64_t reorder_ns = 10000000;
    for (;;) {
        tunix_log_record record{};
        const auto size = read(fd, &record, sizeof(record));
        if (size == 0) {
            return emit(entries, count, watermark, output, destination != nullptr, color, human)
                       ? 0
                       : 1;
        }
        if (size > 0) {
            if (size != sizeof(record) || !valid(record)) {
                fputs("dmesg: invalid native log record\n", stderr);
                return 1;
            }
            if (count == capacity) {
                if (follow) {
                    if (!emit(entries, count, watermark, output, destination != nullptr, color,
                              human))
                        return 1;
                    count = 0;
                } else {
                    auto* larger =
                        capacity <= SIZE_MAX / sizeof(Entry) / 2
                            ? static_cast<Entry*>(realloc(entries, 2 * capacity * sizeof(Entry)))
                            : nullptr;
                    if (!larger) {
                        fputs("dmesg: insufficient memory for snapshot\n", stderr);
                        return 1;
                    }
                    capacity *= 2;
                    cleanup.memory = entries = larger;
                }
            }
            if (!count)
                started = now();
            entries[count++] = {record, ordinal++};
            if (follow && (count == capacity || now() - started >= reorder_ns)) {
                if (!emit(entries, count, watermark, output, destination != nullptr, color,
                          human)) {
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
                if (!emit(entries, count, watermark, output, destination != nullptr, color,
                          human)) {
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
}

int kernel_log_main(int argc, char** argv) {
    bool follow = false, human = false, no_pager = false;
    const char* destination = nullptr;
    enum class Color { automatic, always, never };
    Color coloring = Color::automatic;
    constexpr int record_option = 256, color_option = 257;
    constexpr option options[] = {{"human", no_argument, nullptr, 'H'},
                                  {"nopager", no_argument, nullptr, 'P'},
                                  {"follow", no_argument, nullptr, 'w'},
                                  {"record", required_argument, nullptr, record_option},
                                  {"color", optional_argument, nullptr, color_option},
                                  {}};
    const auto usage = [] {
        fputs("usage: dmesg [-w|--follow | --record FILE] [-H|--human] "
              "[-P|--nopager] [--color=auto|always|never]\n",
              stderr);
        return 2;
    };
    optind = 0;
    for (int flag; (flag = getopt_long(argc, argv, "HPw", options, nullptr)) != -1;) {
        switch (flag) {
        case 'H':
            human = true;
            break;
        case 'P':
            no_pager = true;
            break;
        case 'w':
        case record_option:
            if (follow)
                return usage();
            follow = true;
            if (flag == record_option)
                destination = optarg;
            break;
        case color_option:
            if (!optarg || !strcmp(optarg, "always"))
                coloring = Color::always;
            else if (!strcmp(optarg, "auto"))
                coloring = Color::automatic;
            else if (!strcmp(optarg, "never"))
                coloring = Color::never;
            else
                return usage();
            break;
        default:
            return usage();
        }
    }
    if (optind != argc)
        return usage();
    // Persisted diagnostics remain plain text. Pipelines may request SGR tags
    // explicitly (e.g. dmesg --color=always | less -R); ordinary redirection is plain.
    bool color = !destination && (coloring == Color::always ||
                                  (coloring == Color::automatic && isatty(STDOUT_FILENO)));
    if (human && destination) {
        fputs("dmesg: --record uses stable monotonic timestamps\n", stderr);
        return 2;
    }
    Pager pager;
    if (human && !follow && !no_pager && isatty(STDOUT_FILENO) && pager.open(color) &&
        !pager.color_supported)
        color = false; // BusyBox less escapes terminal control bytes.
    HumanTime format(human);
    const int result = dump(follow, destination, pager.output ? pager.output : stdout, color,
                            human ? &format : nullptr);
    return pager.finish(result, errno);
}
