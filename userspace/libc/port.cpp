// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Small portable interfaces shared by native application ports. */
#include <unistd.h>
#include <fcntl.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libgen.h>
#include <limits.h>
#include <getopt.h>
#include "exec_vector.hpp"
#include "thread_internal.hpp"

extern "C" {
char* optarg;
int optind = 1, opterr = 1, optopt;
}

namespace {
size_t option_offset = 1;
int end_index = -1;
}

extern "C" int getopt(int argc, char* const argv[], const char* options) {
    // optind=0 is the explicit GNU-style full reset used by BusyBox.
    if (optind <= 0) {
        optind = 1;
        option_offset = 1;
        end_index = -1;
    }
    optarg = nullptr;
    if (end_index == optind)
        return -1;
    end_index = -1;
    if (optind >= argc || !argv[optind]) {
        end_index = optind;
        return -1;
    }
    const char* word = argv[optind];
    if (option_offset == 1) {
        if (word[0] != '-' || !word[1]) {
            end_index = optind;
            return -1; // POSIX ordering: do not permute operands.
        }
        if (word[1] == '-' && !word[2]) {
            end_index = ++optind;
            return -1;
        }
    }
    if (*options == '+')
        ++options;
    const bool quiet = *options == ':';
    if (quiet)
        ++options;
    const unsigned char option = word[option_offset++];
    const char* found = option == ':' ? nullptr : strchr(options, option);
    if (!word[option_offset]) {
        ++optind;
        option_offset = 1;
    }
    if (!found) {
        optopt = option;
        if (opterr && !quiet)
            fprintf(stderr, "%s: invalid option -- %c\n", argv[0], option);
        return '?';
    }
    if (found[1] == ':') {
        if (option_offset != 1) {
            optarg = argv[optind] + option_offset;
            ++optind;
            option_offset = 1;
        } else if (found[2] != ':') {
            if (optind == argc) {
                optopt = option;
                if (opterr && !quiet)
                    fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], option);
                return quiet ? ':' : '?';
            }
            optarg = argv[optind++];
        }
    }
    return option;
}

extern "C" int getopt_long(int argc, char* const argv[], const char* options,
                           const struct option* choices, int* selected) {
    if (optind <= 0) {
        optind = 1;
        option_offset = 1;
        end_index = -1;
    }
    if (end_index == optind || option_offset != 1 || optind >= argc || !argv[optind] ||
        strncmp(argv[optind], "--", 2) || !argv[optind][2])
        return getopt(argc, argv, options);
    optarg = nullptr;
    const auto* word = argv[optind++] + 2;
    const auto* equals = strchr(word, '=');
    const auto length = equals ? size_t(equals - word) : strlen(word);
    int match = -1;
    bool ambiguous = false;
    for (int i = 0; choices && choices[i].name; ++i) {
        if (strncmp(word, choices[i].name, length))
            continue;
        if (strlen(choices[i].name) == length) {
            match = i;
            ambiguous = false;
            break;
        }
        if (match >= 0)
            ambiguous = true;
        match = i;
    }
    const auto* mode = options + (*options == '+');
    const bool quiet = *mode == ':';
    if (match < 0 || ambiguous || !length) {
        optopt = 0;
        if (opterr && !quiet)
            fprintf(stderr, "%s: unknown or ambiguous option -- %s\n", argv[0], word);
        return '?';
    }
    const auto& choice = choices[match];
    if ((equals && choice.has_arg == no_argument) || choice.has_arg < 0 || choice.has_arg > 2) {
        optopt = choice.val;
        if (opterr && !quiet)
            fprintf(stderr, "%s: option does not accept an argument -- %s\n", argv[0], word);
        return '?';
    }
    if (equals)
        optarg = const_cast<char*>(equals + 1);
    else if (choice.has_arg == required_argument) {
        if (optind == argc) {
            optopt = choice.val;
            if (opterr && !quiet)
                fprintf(stderr, "%s: option requires an argument -- %s\n", argv[0], word);
            return quiet ? ':' : '?';
        }
        optarg = argv[optind++];
    }
    if (selected)
        *selected = match;
    if (choice.flag) {
        *choice.flag = choice.val;
        return 0;
    }
    return choice.val;
}

extern "C" char* basename(char* path) {
    static char dot[] = ".";
    if (!path || !*path)
        return dot;
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/')
        path[--end] = 0;
    if (end == 1 && path[0] == '/')
        return path;
    char* last = strrchr(path, '/');
    return last ? last + 1 : path;
}

extern "C" char* dirname(char* path) {
    static char dot[] = ".";
    if (!path || !*path)
        return dot;
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/')
        --end;
    while (end && path[end - 1] != '/')
        --end;
    if (!end)
        return dot;
    while (end > 1 && path[end - 1] == '/')
        --end;
    path[end] = 0;
    return path;
}

extern "C" int vasprintf(char** output, const char* format, va_list args) {
    *output = nullptr;
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    if (length < 0)
        return -1;
    if (length == INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    char* buffer = static_cast<char*>(malloc(static_cast<size_t>(length) + 1));
    if (!buffer)
        return -1;
    va_copy(copy, args);
    const int written = vsnprintf(buffer, static_cast<size_t>(length) + 1, format, copy);
    va_end(copy);
    if (written < 0 || written > length) {
        free(buffer);
        if (written > length)
            errno = EOVERFLOW;
        return -1;
    }
    *output = buffer;
    return written;
}

extern "C" int asprintf(char** output, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vasprintf(output, format, args);
    va_end(args);
    return result;
}

extern "C" int lstat(const char* name, struct stat* result) {
    return fstatat(AT_FDCWD, name, result, AT_SYMLINK_NOFOLLOW);
}

extern "C" int utimes(const char* name, const timeval values[2]) {
    if (!values)
        return utimensat(AT_FDCWD, name, nullptr, 0);
    timespec converted[2];
    for (int i = 0; i != 2; ++i) {
        if (values[i].tv_usec < 0 || values[i].tv_usec >= 1000000) {
            errno = EINVAL;
            return -1;
        }
        converted[i] = {values[i].tv_sec, values[i].tv_usec * 1000};
    }
    return utimensat(AT_FDCWD, name, converted, 0);
}

extern "C" int vdprintf(int fd, const char* format, va_list args) {
    tunix::thread::DeferCancellation defer;
    char* text;
    const int length = vasprintf(&text, format, args);
    if (length < 0)
        return -1;
    size_t done = 0;
    while (done < static_cast<size_t>(length)) {
        const ssize_t result = write(fd, text + done, length - done);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0) {
            if (!result)
                errno = EIO;
            const int error = errno;
            free(text);
            errno = error;
            return -1;
        }
        done += result;
    }
    free(text);
    return length;
}

extern "C" int dprintf(int fd, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vdprintf(fd, format, args);
    va_end(args);
    return result;
}

namespace {
int exec_or_script(const char* file, char* const argv[], char* const envp[],
                   bool* script_attempted = nullptr) {
    execve(file, argv, envp);
    if (errno != ENOEXEC)
        return -1;
    // Once a script is found, an interpreter failure must not resume PATH search.
    if (script_attempted)
        *script_attempted = true;
    size_t count = 0;
    while (argv[count]) {
        if (++count > TU_ARG_MAX / sizeof(char*)) {
            errno = E2BIG;
            return -1;
        }
    }
    tunix::libc::ExecVector vector;
    if (!vector.prepare(count + 3))
        return -1;
    auto** script = vector.data;
    script[0] = const_cast<char*>("sh");
    script[1] = const_cast<char*>(file);
    for (size_t i = 1; i < count; ++i)
        script[i + 1] = argv[i];
    script[(count ? count : 1) + 1] = nullptr;
    return execve("/bin/sh", script, envp);
}
}

extern "C" int execv(const char* file, char* const argv[]) {
    return execve(file, argv, environ);
}

extern "C" int execvp(const char* file, char* const argv[]) {
    return execvpe(file, argv, environ);
}

extern "C" int execvpe(const char* file, char* const argv[], char* const envp[]) {
    if (!*file) {
        errno = ENOENT;
        return -1;
    }
    if (strchr(file, '/'))
        return exec_or_script(file, argv, envp);
    const char* path = getenv("PATH");
    if (!path)
        path = "/bin";
    const size_t length = strlen(file);
    bool denied = false;
    for (;;) {
        const char* end = strchr(path, ':');
        const size_t prefix = end ? static_cast<size_t>(end - path) : strlen(path);
        if (prefix + length + 2 > PATH_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
        char candidate[PATH_MAX];
        memcpy(candidate, path, prefix);
        size_t used = prefix;
        if (prefix)
            candidate[used++] = '/';
        memcpy(candidate + used, file, length + 1);
        bool script_attempted = false;
        exec_or_script(candidate, argv, envp, &script_attempted);
        if (script_attempted)
            return -1;
        if (errno == EACCES)
            denied = true;
        else if (errno != ENOENT && errno != ENOTDIR)
            return -1;
        if (!end)
            break;
        path = end + 1;
    }
    errno = denied ? int(EACCES) : int(ENOENT);
    return -1;
}

extern "C" int lockf(int fd, int command, off_t length) {
    struct flock range{};
    range.l_type = F_WRLCK;
    range.l_whence = SEEK_CUR;
    range.l_len = length;
    switch (command) {
    case F_ULOCK:
        range.l_type = F_UNLCK;
        return fcntl(fd, F_SETLK, &range);
    case F_LOCK:
        return fcntl(fd, F_SETLKW, &range);
    case F_TLOCK:
        return fcntl(fd, F_SETLK, &range);
    case F_TEST:
        if (fcntl(fd, F_GETLK, &range) == -1)
            return -1;
        if (range.l_type == F_UNLCK)
            return 0;
        errno = EACCES;
        return -1;
    default:
        errno = EINVAL;
        return -1;
    }
}

extern "C" [[noreturn]] void __assert_fail(const char* expression, const char* file, unsigned line,
                                           const char* function) {
    fprintf(stderr, "%s:%u: %s: assertion failed: %s\n", file, line, function, expression);
    abort();
}

namespace {
enum class Temporary { file, directory, name };

int temporary(char* pattern, Temporary kind, int flags = 0) {
    const size_t length = strlen(pattern);
    if (length < 6 || strcmp(pattern + length - 6, "XXXXXX")) {
        errno = EINVAL;
        return -1;
    }
    // Uniqueness comes from O_EXCL, not secrecy of this name generator.
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        uint64_t value;
        if (getentropy(&value, sizeof(value)))
            return -1;
        for (size_t i = length - 6; i < length; ++i) {
            pattern[i] = "abcdefghijklmnopqrstuvwxyz0123456789"[value % 36];
            value /= 36;
        }
        if (kind == Temporary::name) {
            struct stat info{};
            if (lstat(pattern, &info))
                return errno == ENOENT ? 0 : -1;
        } else {
            const int result = kind == Temporary::directory
                                   ? mkdir(pattern, 0700)
                                   : open(pattern, O_RDWR | O_CREAT | O_EXCL | flags, 0600);
            if (result >= 0 || errno != EEXIST)
                return result;
        }
    }
    errno = EEXIST;
    return -1;
}
}

extern "C" int mkstemp(char* pattern) {
    return temporary(pattern, Temporary::file);
}

extern "C" int mkostemp(char* pattern, int flags) {
    if (flags & ~(O_CLOEXEC | O_APPEND | O_SYNC)) {
        errno = EINVAL;
        return -1;
    }
    return temporary(pattern, Temporary::file, flags);
}

extern "C" char* mkdtemp(char* pattern) {
    return temporary(pattern, Temporary::directory) ? nullptr : pattern;
}

extern "C" char* mktemp(char* pattern) {
    if (temporary(pattern, Temporary::name))
        *pattern = 0;
    return pattern;
}
