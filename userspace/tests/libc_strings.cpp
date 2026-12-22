// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <string.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* label) {
    if (!value) {
        const char prefix[] = "libc strings: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(95);
    }
}
}

extern "C" void libc_string_tests() {
    auto* mapping =
        static_cast<char*>(mmap(nullptr, 3 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(mapping != MAP_FAILED, "reserve guards");
    char* page = mapping + 4096;
    check(!mprotect(page, 4096, PROT_READ | PROT_WRITE), "map test page");
    char copy[512];
    // Every alignment, including strings whose NUL is the final mapped byte.
    // Volatile function pointers prevent compiler folding of boundary probes.
    auto* (*volatile search)(const void*, int, size_t) = memchr;
    auto* (*volatile find)(const char*, int) = strchr;
    auto* (*volatile copy_string)(char*, const char*) = stpcpy;
    void* (*volatile copy_end)(void*, const void*, size_t) = mempcpy;
    for (size_t length = 0; length < 256; ++length) {
        char* s = page + 4095 - length;
        memset(s, 'x', length);
        s[length] = 0;
        check(copy_end(copy, s, length + 1) == copy + length + 1 && !memcmp(copy, s, length + 1),
              "memory copy end at guard");
        check(copy_end(copy, s, 0) == copy, "empty memory end copy");
        check(search(s, 0, length) == nullptr, "bounded search excludes NUL");
        check(search(s, 0, length + 1) == s + length, "bounded search finds NUL");
        check(find(s, 'z') == nullptr && find(s, 0) == s + length, "unbounded search");
        check(strnlen(s, length) == length && strnlen(s, 4096) == length, "bounded length");
        check(copy_string(copy, s) == copy + length, "copy end pointer");
        check(!strcmp(copy, s) && !memcmp(copy, s, length + 1), "copy bytes");
        check(strrchr(s, 'x') == (length ? s + length - 1 : nullptr), "reverse search");
        check(strspn(s, "xy") == length && strcspn(s, "yz") == length, "span at guard");
        check(strpbrk(s, "yz") == nullptr && strstr(s, "xy") == nullptr, "missing suffix");
    }
    const char high[] = {char(0xff), 0};
    const char low[] = {char(0x7f), 0};
    check(strcmp(high, low) > 0 && strncmp(high, low, 1) > 0 && memcmp(high, low, 1) > 0,
          "unsigned comparisons");
    check(strchr(high, 0x1ff) == high && memchr(high, -1, 1) == high, "byte conversion");
    memset(copy, 'z', sizeof(copy));
    check(stpncpy(copy, "ab", 8) == copy + 2, "bounded copy short end");
    for (unsigned i = 2; i < 8; ++i) {
        check(copy[i] == 0, "bounded copy padding");
    }
    check(copy[8] == 'z', "bounded copy extent");
    check(strncpy(copy, "abcdef", 3) == copy && !memcmp(copy, "abc", 3), "copy truncation");
    check(stpncpy(copy, "abcdef", 3) == copy + 3, "bounded copy full end");
    strcpy(copy, "abc");
    check(strcat(copy, "def") == copy && !strcmp(copy, "abcdef"), "concatenation");
    strncat(copy, "ghijk", 2);
    check(!strcmp(copy, "abcdefgh"), "bounded concatenation");
    check(strstr(copy, "cdefg") == copy + 2 && strstr(copy, "") == copy, "substring");
    // Long repetitive needles exercise the two-way search rather than short cases.
    memset(page, 'a', 4094);
    page[4094] = 'b';
    page[4095] = 0;
    memset(copy, 'a', 255);
    copy[255] = 'b';
    copy[256] = 0;
    check(strstr(page, copy) == page + 4094 - 255, "repetitive long substring");
    check(!munmap(mapping, 3 * 4096), "release guards");
    const char marker[] = "userspace: libc string boundaries passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
