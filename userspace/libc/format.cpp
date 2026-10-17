#include <stdio.h>
#include <limits.h>
#include <string.h>
#include "format_internal.h"

namespace {
struct Buffer {
    char* bytes;
    size_t capacity, used;
};

int emit(void* context, const char* text, size_t size) {
    auto& output = *static_cast<Buffer*>(context);
    size_t copied = output.capacity ? output.capacity - 1 - output.used : 0;
    if (copied > size) {
        copied = size;
    }
    if (copied) {
        memcpy(output.bytes + output.used, text, copied);
        output.used += copied;
    }
    return 0; // Truncation is not a formatting error.
}

int format(char* output, size_t capacity, const char* text, va_list args) {
    Buffer buffer{output, capacity, 0};
    tunix_format_sink sink{&buffer, emit, 0};
    const int result = __tunix_format(&sink, text, args);
    if (capacity) {
        output[buffer.used] = 0;
    }
    return result;
}
}

extern "C" {
int vsnprintf(char* output, size_t capacity, const char* text, va_list args) {
    if (capacity > INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return format(output, capacity, text, args);
}

int snprintf(char* output, size_t capacity, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vsnprintf(output, capacity, text, args);
    va_end(args);
    return result;
}

int vsprintf(char* output, const char* text, va_list args) {
    return format(output, SIZE_MAX, text, args);
}

int sprintf(char* output, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vsprintf(output, text, args);
    va_end(args);
    return result;
}

int fprintf(FILE* file, const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfprintf(file, text, args);
    va_end(args);
    return result;
}

int vprintf(const char* text, va_list args) {
    return vfprintf(stdout, text, args);
}

int printf(const char* text, ...) {
    va_list args;
    va_start(args, text);
    const int result = vfprintf(stdout, text, args);
    va_end(args);
    return result;
}

void perror(const char* prefix) {
    const int saved = errno;
    fprintf(stderr, "%s%s%s\n", prefix ? prefix : "", prefix && *prefix ? ": " : "",
            strerror(saved));
    errno = saved;
}
}
