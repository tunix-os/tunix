// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
unsigned attempts, live, fail_at;
}

extern "C" void* __real_calloc(size_t, size_t);
extern "C" void __real_free(void*);

// Link wrapping touches this test's direct calls, not the sanitizer's allocator.
extern "C" void* __wrap_calloc(size_t count, size_t size) {
    if (attempts++ == fail_at)
        return nullptr;
    void* result = __real_calloc(count, size);
    if (result)
        ++live;
    return result;
}

extern "C" void __wrap_free(void* pointer) {
    if (pointer) {
        if (!live)
            abort();
        --live;
    }
    __real_free(pointer);
}

int main() {
    // AF_UNSPEC without a socket type creates four results. Fail each allocation
    // in turn, including after partially linked nodes, then prove reuse succeeds.
    for (fail_at = 0; fail_at <= 4; ++fail_at) {
        attempts = 0;
        addrinfo* result = reinterpret_cast<addrinfo*>(1);
        const int error = getaddrinfo(nullptr, "80", nullptr, &result);
        if (fail_at < 4) {
            if (error != EAI_MEMORY || result || live)
                return 1;
        } else {
            if (error || !result || live != 4)
                return 2;
            freeaddrinfo(result);
            if (live)
                return 3;
        }
    }
    freeaddrinfo(nullptr);
    puts("PASS: numeric resolver partial-allocation reclamation");
    return 0;
}
