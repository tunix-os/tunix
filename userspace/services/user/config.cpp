// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "config.hpp"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace service::users {
int Config::parse(const char* data, size_t bytes) {
    if (!data)
        return EINVAL;
    Config proposed = *this;
    unsigned seen = 0;
    size_t at = 0;
    while (at < bytes) {
        const size_t begin = at;
        while (at < bytes && data[at] != '\n')
            ++at;
        size_t end = at;
        if (at < bytes)
            ++at;
        if (end > begin && data[end - 1] == '\r')
            --end;
        if (end == begin || data[begin] == '#')
            continue;
        size_t equals = begin;
        while (equals < end && data[equals] != '=')
            ++equals;
        if (equals == end || equals + 1 == end)
            return EINVAL;
        uint64_t value = 0;
        for (size_t i = equals + 1; i < end; ++i) {
            if (data[i] < '0' || data[i] > '9')
                return EINVAL;
            const unsigned digit = unsigned(data[i] - '0');
            if (value > (UINT_MAX - digit) / 10)
                return EINVAL;
            value = value * 10 + digit;
        }

        struct Rule {
            const char* name;
            unsigned minimum, maximum;
        };

        static constexpr Rule rules[]{{"workers", 1, UINT_MAX},
                                      {"password_cost", 3, 7},
                                      {"attempts", 1, 64},
                                      {"denied_delay_ms", 100, 5000},
                                      {"conversation_timeout_ms", 10000, 300000},
                                      {"rate_window_ms", 1000, 60000},
                                      {"sudo_timeout_ms", 0, UINT_MAX}};
        unsigned index = 0;
        for (; index < sizeof(rules) / sizeof(*rules); ++index)
            if (strlen(rules[index].name) == equals - begin &&
                !memcmp(data + begin, rules[index].name, equals - begin))
                break;
        if (index == sizeof(rules) / sizeof(*rules) || (seen & (1u << index)) ||
            value < rules[index].minimum || value > rules[index].maximum)
            return EINVAL;
        seen |= 1u << index;
        switch (index) {
        case 0:
            proposed.workers = unsigned(value);
            break;
        case 1:
            proposed.password_cost = unsigned(value);
            break;
        case 2:
            proposed.attempts = unsigned(value);
            break;
        case 3:
            proposed.denied_delay = value * 1000000;
            break;
        case 4:
            proposed.conversation_timeout = value * 1000000;
            break;
        case 5:
            proposed.rate_window = value * 1000000;
            break;
        case 6:
            proposed.sudo_timeout = value * 1000000;
            break;
        }
    }
    *this = proposed; // Parse errors never publish a partial configuration.
    return 0;
}

int Config::load(const char* path, uint32_t owner) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT ? 0 : errno;
    struct stat info{};
    int error = fstat(fd, &info) ? errno : 0;
    if (!error && (!S_ISREG(info.st_mode) || info.st_uid != owner || (info.st_mode & 0022) ||
                   info.st_size < 0))
        error = EPERM;
    char initial[256];
    const size_t size = error ? 0 : size_t(info.st_size);
    auto* data = size <= sizeof(initial) ? initial : static_cast<char*>(malloc(size));
    if (!data)
        error = ENOMEM;
    size_t used = 0;
    while (!error && used < size) {
        const auto count = read(fd, data + used, size - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            error = errno;
        else if (!count)
            error = EIO;
        else
            used += size_t(count);
    }
    close(fd);
    if (!error)
        error = parse(data, used);
    if (data != initial)
        free(data);
    return error;
}
}
