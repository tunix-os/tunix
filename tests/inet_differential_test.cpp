// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <initializer_list>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <cstdint>
extern "C" int tunix_inet_pton(int, const char*, void*);
extern "C" const char* tunix_inet_ntop(int, const void*, char*, socklen_t);

namespace {
uint64_t state = 0x123456789abcdef;

uint32_t next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return uint32_t(state);
}

void compare(int family, const char* text) {
    uint8_t ours[16], reference[16];
    memset(ours, 0xa5, 16);
    const int actual = tunix_inet_pton(family, text, ours),
              expected = inet_pton(family, text, reference);
    if (actual != expected) {
        fprintf(stderr, "parse mismatch family=%d text=%s ours=%d host=%d\n", family, text, actual,
                expected);
        assert(false);
    }
    if (actual == 1)
        assert(!memcmp(ours, reference, family == AF_INET ? 4 : 16));
    else
        for (auto byte : ours)
            assert(byte == 0xa5);
}
}

int main() {
    auto* pages = static_cast<char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(pages != MAP_FAILED && !mprotect(pages + 4096, 4096, PROT_NONE));
    for (unsigned round = 0; round < 50000; ++round) {
        uint8_t address[16], decoded[16];
        for (auto& byte : address)
            byte = uint8_t(next());
        if (round % 3 == 0)
            memset(address + (round % 8) * 2, 0, 16 - (round % 8) * 2);
        for (int family : {AF_INET, AF_INET6}) {
            char ours[46], reference[46];
            assert(tunix_inet_ntop(family, address, ours, sizeof(ours)));
            assert(inet_ntop(family, address, reference, sizeof(reference)));
            compare(family, ours);
            compare(family, reference);
            assert(inet_pton(family, ours, decoded) == 1 &&
                   !memcmp(decoded, address, family == AF_INET ? 4 : 16));
            const size_t length = strlen(ours);
            if (round < 100)
                for (unsigned capacity = 0; capacity < 47; ++capacity) {
                    char* target = pages + 4096 - capacity;
                    memset(target, 0xa5, capacity);
                    const auto* result = tunix_inet_ntop(family, address, target, capacity);
                    assert(bool(result) == (capacity > length));
                    if (!result)
                        for (unsigned i = 0; i < capacity; ++i)
                            assert(uint8_t(target[i]) == 0xa5);
                }
        }
        constexpr char alphabet[] = "0123456789abcdefABCDEF:.xyz% \t";
        const auto length = next() % 65;
        char* text = pages + 4096 - length - 1;
        for (unsigned i = 0; i < length; ++i)
            text[i] = alphabet[next() % (sizeof(alphabet) - 1)];
        text[length] = 0;
        compare(AF_INET, text);
        compare(AF_INET6, text);
    }
    assert(!munmap(pages, 8192));
    puts("PASS: numeric address differential fuzz and guard pages");
}
