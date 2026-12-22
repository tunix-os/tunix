// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* label) {
    if (!value) {
        const char prefix[] = "libc format: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(98);
    }
}

void* concurrent(void*) {
    for (unsigned i = 0; i < 200; ++i) {
        char buffer[128];
        const auto n = snprintf(buffer, sizeof(buffer), "%08x %.6f", i, double(i) / 8);
        char* end;
        check(n > 0 && strtoul(buffer, &end, 16) == i && *end == ' ', "concurrent format/parse");
    }
    return nullptr;
}
}

extern "C" void libc_format_tests() {
    char buffer[256];
    check(snprintf(buffer, sizeof(buffer), "%+08d %#x %#o %.3s", -42, 0xab, 9, "abcdef") == 21 &&
              !strcmp(buffer, "-0000042 0xab 011 abc"),
          "integer flags");
    check(snprintf(buffer, sizeof(buffer), "%2$d/%1$d", 3, 7) == 3 && !strcmp(buffer, "7/3"),
          "positional arguments");
    check(snprintf(buffer, sizeof(buffer), "%*.*s", -6, 3, "abcdef") == 6 &&
              !strcmp(buffer, "abc   "),
          "dynamic width/precision");
    int count = -1;
    check(snprintf(buffer, sizeof(buffer), "abc%nZ", &count) == 4 && count == 3,
          "count conversion");
    memset(buffer, 'z', sizeof(buffer));
    check(snprintf(buffer, 4, "%s", "abcdef") == 6 && !memcmp(buffer, "abc\0z", 5),
          "truncation and terminator");
    check(snprintf(nullptr, 0, "%d:%s", 123, "abc") == 7, "zero-capacity size query");
    check(snprintf(buffer, 1, "%s", "abc") == 3 && !buffer[0], "one-byte output");
    check(snprintf(buffer, sizeof(buffer), "%.2f %.1e %.4g %.1a", 1.25, 12.5, 12.5, 1.5) > 0 &&
              !strcmp(buffer, "1.25 1.2e+01 12.5 0x1.8p+0"),
          "floating formats");
    check(snprintf(buffer, sizeof(buffer), "%.0f %.0f %f", 2.5, 3.5, -0.0) > 0 &&
              !strcmp(buffer, "2 4 -0.000000"),
          "ties to even and negative zero");
    check(snprintf(buffer, sizeof(buffer), "%.5Lf", 1.0L / 32) == 7 && !strcmp(buffer, "0.03125"),
          "long double");
    check(snprintf(buffer, sizeof(buffer), "%ls", L"ascii") == 5 && !strcmp(buffer, "ascii"),
          "C-locale wide format");
    check(snprintf(buffer, sizeof(buffer), "%lc", unsigned(0x100)) == -1 && errno == EILSEQ,
          "reject non-C-locale wide character");
    const char* invalid = "%Q";
    check(snprintf(buffer, sizeof(buffer), invalid) == -1 && errno == EINVAL, "invalid conversion");
    errno = EINVAL;
    check(snprintf(buffer, sizeof(buffer), "%m") == 16 && !strcmp(buffer, strerror(EINVAL)),
          "errno formatting");

    char* end;
    const char* none = " \t-xyz";
    errno = 123;
    check(strtol(none, &end, 10) == 0 && end == none && errno == 123, "no conversion");
    check(strtol(" \t-0x7f!", &end, 0) == -127 && *end == '!', "base/sign/end pointer");
    check(strtol("0x", &end, 0) == 0 && *end == 'x', "incomplete hex prefix");
    check(strtol("0779", &end, 0) == 63 && *end == '9', "octal autodetection");
    check(strtol("z", &end, 36) == 35 && !*end, "base 36");
    check(strtoll("-9223372036854775808", &end, 10) == LLONG_MIN && !*end, "signed minimum");
    check(strtoll("9223372036854775807", &end, 10) == LLONG_MAX && !*end, "signed maximum");
    check(strtoll("92233720368547758080!", &end, 10) == LLONG_MAX && errno == ERANGE && *end == '!',
          "signed overflow consumes digits");
    check(strtoll("-9223372036854775809", &end, 10) == LLONG_MIN && errno == ERANGE,
          "signed underflow");
    check(strtoull("18446744073709551615", &end, 10) == ULLONG_MAX && !*end, "unsigned maximum");
    check(strtoull("18446744073709551616", &end, 10) == ULLONG_MAX && errno == ERANGE,
          "unsigned overflow");
    check(strtoull("-1", &end, 10) == ULLONG_MAX && !*end, "unsigned negation");
    check(!strtol(none, &end, 1) && errno == EINVAL && end == none, "invalid base");
    for (int c = -1; c < 256; ++c) {
        check(bool(isdigit(c)) == (c >= '0' && c <= '9'), "ctype digit domain");
        check(tolower(c) == (c >= 'A' && c <= 'Z' ? c + 32 : c), "ctype lowercase domain");
        check(toupper(c) == (c >= 'a' && c <= 'z' ? c - 32 : c), "ctype uppercase domain");
    }
    for (int base = 2; base <= 36; ++base) {
        const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
        uint64_t state = 0x123456789abcdef;
        for (unsigned sample = 0; sample < 64; ++sample) {
            state = state * 6364136223846793005ull + 1;
            char* cursor = buffer + sizeof(buffer) - 1;
            *cursor = 0;
            uint64_t value = state;
            do {
                *--cursor = digits[value % base];
                value /= base;
            } while (value);
            check(strtoumax(cursor, &end, base) == state && !*end, "all-base integer round trip");
        }
    }
    int descriptors[2];
    check(!pipe(descriptors), "format pipe");
    FILE* stream = fdopen(descriptors[1], "w");
    check(stream && fprintf(stream, "%s=%d %.2f\n", "value", 42, 1.5) == 14, "stream formatting");
    check(!fclose(stream), "stream flush");
    check(read(descriptors[0], buffer, sizeof(buffer)) == 14 &&
              !memcmp(buffer, "value=42 1.50\n", 14),
          "stream format bytes");
    close(descriptors[0]);
    check(!pipe(descriptors), "unbuffered format pipe");
    stream = fdopen(descriptors[1], "w");
    check(stream && !setvbuf(stream, nullptr, _IONBF, 0), "unbuffered stream");
    check(fprintf(stream, "%s:%d:%x", "now", 123, 255) == 10, "unbuffered formatting");
    check(read(descriptors[0], buffer, sizeof(buffer)) == 10 && !memcmp(buffer, "now:123:ff", 10),
          "unbuffered formatting completes before return");
    fclose(stream);
    close(descriptors[0]);
    stream = fopen("/bin/init", "r");
    check(stream && fprintf(stream, "bad") == -1 && errno == EBADF && ferror(stream),
          "readonly stream formatting");
    fclose(stream);
    pthread_t threads[4];
    for (auto& thread : threads) {
        check(!pthread_create(&thread, nullptr, concurrent, nullptr), "thread");
    }
    for (auto thread : threads) {
        check(!pthread_join(thread, nullptr), "join");
    }
    const char marker[] = "userspace: libc formatting/conversions passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
