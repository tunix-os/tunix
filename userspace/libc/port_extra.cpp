// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <unistd.h>
#include <utime.h>
#include <time.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <fcntl.h>
#include <string.h>
#include <limits.h>
#include <tunix/sysctl.h>
#include <stdarg.h>
#include <stdio.h>
#include <err.h>
#include "exec_vector.hpp"

namespace {
const char* program_name = "";

bool exec_arguments(tunix::libc::ExecVector& args, const char* first, va_list& list) {
    va_list scan;
    va_copy(scan, list);
    size_t count = 0;
    for (auto* value = first; value; value = va_arg(scan, const char*)) {
        if (++count > TU_ARG_MAX / sizeof(char*)) {
            va_end(scan);
            errno = E2BIG;
            return false;
        }
    }
    va_end(scan);
    if (!args.prepare(count + 1))
        return false;
    size_t i = 0;
    for (auto* value = first; value; value = va_arg(list, const char*))
        args.data[i++] = const_cast<char*>(value);
    args.data[i] = nullptr;
    return true;
}
}

extern "C" {
void vwarnx(const char* format, va_list args) {
    const int saved = errno;
    flockfile(stderr);
    fprintf(stderr, "%s: ", getprogname());
    if (format)
        vfprintf(stderr, format, args);
    fputc('\n', stderr);
    funlockfile(stderr);
    errno = saved;
}

void vwarn(const char* format, va_list args) {
    const int saved = errno;
    flockfile(stderr);
    fprintf(stderr, "%s: ", getprogname());
    if (format) {
        vfprintf(stderr, format, args);
        fputs(": ", stderr);
    }
    fprintf(stderr, "%s\n", strerror(saved));
    funlockfile(stderr);
    errno = saved;
}

void warn(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vwarn(format, args);
    va_end(args);
}

void warnx(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vwarnx(format, args);
    va_end(args);
}

void verr(int status, const char* format, va_list args) {
    vwarn(format, args);
    exit(status);
}

void verrx(int status, const char* format, va_list args) {
    vwarnx(format, args);
    exit(status);
}

void err(int status, const char* format, ...) {
    va_list args;
    va_start(args, format);
    verr(status, format, args);
}

void errx(int status, const char* format, ...) {
    va_list args;
    va_start(args, format);
    verrx(status, format, args);
}

int gethostname(char* output, size_t capacity) {
    struct utsname identity;
    if (uname(&identity))
        return -1;
    const size_t length = strlen(identity.nodename) + 1;
    if (capacity < length) {
        // POSIX leaves termination unspecified on truncation; Linux reports
        // ENAMETOOLONG. Never overrun a short caller allocation.
        if (capacity)
            memcpy(output, identity.nodename, capacity);
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(output, identity.nodename, length);
    return 0;
}

div_t div(int numerator, int denominator) {
    return {numerator / denominator, numerator % denominator};
}

ldiv_t ldiv(long numerator, long denominator) {
    return {numerator / denominator, numerator % denominator};
}

lldiv_t lldiv(long long numerator, long long denominator) {
    return {numerator / denominator, numerator % denominator};
}

int abs(int value) {
    return value < 0 ? -value : value;
}

long labs(long value) {
    return value < 0 ? -value : value;
}

long long llabs(long long value) {
    return value < 0 ? -value : value;
}

int execl(const char* file, const char* first, ...) {
    tunix::libc::ExecVector args;
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    va_end(list);
    return ready ? execv(file, args.data) : -1;
}

int execlp(const char* file, const char* first, ...) {
    tunix::libc::ExecVector args;
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    va_end(list);
    return ready ? execvp(file, args.data) : -1;
}

int execle(const char* file, const char* first, ...) {
    tunix::libc::ExecVector args;
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    char* const* environment = ready ? va_arg(list, char* const*) : nullptr;
    va_end(list);
    return ready ? execve(file, args.data, environment) : -1;
}

void setprogname(const char* value) {
    const char* slash = strrchr(value, '/');
    program_name = slash ? slash + 1 : value;
}

const char* getprogname() {
    return program_name;
}

void __tunix_program_startup(char** arguments) {
    if (*arguments)
        setprogname(*arguments);
}

int getdtablesize() {
    const auto limit = sysconf(_SC_OPEN_MAX);
    return limit < 0 ? -1 : limit > INT_MAX ? INT_MAX : int(limit);
}

long __tunix_memory_pages(int available) {
    tunix_sysctl_request request{};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = TU_SYSCTL_READ;
    strcpy(request.name, available ? "vm.free_pages" : "vm.physical_pages");
    if (tunix_sysctl(&request))
        return -1;
    if (request.value > LONG_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return long(request.value);
}

int gettimeofday(timeval* value, void* zone) {
    if (zone) {
        errno = EINVAL;
        return -1;
    }
    timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now))
        return -1;
    if (value)
        *value = {now.tv_sec, now.tv_nsec / 1000};
    return 0;
}

int utime(const char* path, const utimbuf* values) {
    if (!values)
        return utimensat(AT_FDCWD, path, nullptr, 0);
    const timespec times[2] = {{values->actime, 0}, {values->modtime, 0}};
    return utimensat(AT_FDCWD, path, times, 0);
}
}
