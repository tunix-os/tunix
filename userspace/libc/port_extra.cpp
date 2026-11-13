#include <stdlib.h>
#include <unistd.h>
#include <utime.h>
#include <time.h>
#include <sys/time.h>
#include <fcntl.h>
#include <string.h>
#include <limits.h>

namespace {
const char* program_name = "";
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
