// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/random.h>
#include <stdlib.h>
#include <tunix.h>
extern "C" {
int getentropy(void* output, size_t count) {
    if (count > 256) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        const auto result = getrandom(output, count, 0);
        if (result == ssize_t(count))
            return 0;
        if (result < 0 && errno == EINTR)
            continue;
        if (result >= 0)
            errno = EIO;
        return -1;
    }
}

void arc4random_buf(void* output, size_t count) {
    const int saved = errno;
    auto* p = static_cast<unsigned char*>(output);
    while (count) {
        const auto result = getrandom(p, count, 0);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0)
            abort();
        p += result;
        count -= size_t(result);
    }
    errno = saved;
}

uint32_t arc4random() {
    uint32_t result;
    arc4random_buf(&result, sizeof(result));
    return result;
}

uint32_t arc4random_uniform(uint32_t upper) {
    if (upper < 2)
        return 0;
    const uint32_t minimum = -upper % upper;
    for (;;) {
        const auto value = arc4random();
        if (value >= minimum)
            return value % upper;
    }
}
}
