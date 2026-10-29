/* Small portable interfaces shared by native application ports. */
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libgen.h>
#include <limits.h>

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
    if (end_index == optind) return -1;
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
    if (*options == '+') ++options;
    const bool quiet = *options == ':';
    if (quiet) ++options;
    const unsigned char option = word[option_offset++];
    const char* found = option == ':' ? nullptr : strchr(options, option);
    if (!word[option_offset]) {
        ++optind;
        option_offset = 1;
    }
    if (!found) {
        optopt = option;
        if (opterr && !quiet) fprintf(stderr, "%s: invalid option -- %c\n", argv[0], option);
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
                if (opterr && !quiet) fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], option);
                return quiet ? ':' : '?';
            }
            optarg = argv[optind++];
        }
    }
    return option;
}

extern "C" char* basename(char* path) {
    static char dot[] = ".";
    if (!path || !*path) return dot;
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/') path[--end] = 0;
    if (end == 1 && path[0] == '/') return path;
    char* last = strrchr(path, '/');
    return last ? last + 1 : path;
}

extern "C" char* dirname(char* path) {
    static char dot[] = ".";
    if (!path || !*path) return dot;
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/') --end;
    while (end && path[end - 1] != '/') --end;
    if (!end) return dot;
    while (end > 1 && path[end - 1] == '/') --end;
    path[end] = 0;
    return path;
}

extern "C" int vasprintf(char** output, const char* format, va_list args) {
    *output = nullptr;
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    if (length < 0) return -1;
    if (length == INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    char* buffer = static_cast<char*>(malloc(static_cast<size_t>(length) + 1));
    if (!buffer) return -1;
    va_copy(copy, args);
    const int written = vsnprintf(buffer, static_cast<size_t>(length) + 1, format, copy);
    va_end(copy);
    if (written < 0 || written > length) {
        free(buffer);
        if (written > length) errno = EOVERFLOW;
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
