#include <stdlib.h>
#include <unistd.h>
#include <utime.h>
#include <time.h>
#include <sys/time.h>
#include <fcntl.h>
#include <string.h>
#include <limits.h>
#include <tunix/sysctl.h>
#include <stdarg.h>

namespace {
const char* program_name = "";

bool exec_arguments(char* (&args)[65], const char* first, va_list& list) {
    unsigned count = 0;
    for (const char* value = first; value; value = va_arg(list, const char*)) {
        if (count == 64) {
            errno = E2BIG;
            return false;
        }
        args[count++] = const_cast<char*>(value);
    }
    args[count] = nullptr;
    return true;
}
}

extern "C" {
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
    char* args[65];
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    va_end(list);
    return ready ? execv(file, args) : -1;
}

int execlp(const char* file, const char* first, ...) {
    char* args[65];
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    va_end(list);
    return ready ? execvp(file, args) : -1;
}

int execle(const char* file, const char* first, ...) {
    char* args[65];
    va_list list;
    va_start(list, first);
    const bool ready = exec_arguments(args, first, list);
    char* const* environment = ready ? va_arg(list, char* const*) : nullptr;
    va_end(list);
    return ready ? execve(file, args, environment) : -1;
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
