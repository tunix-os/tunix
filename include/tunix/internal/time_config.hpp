// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <tunix/system_settings.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tunix::time_config {
inline constexpr char database[] = "/usr/share/zoneinfo/";
inline constexpr char localtime_path[] = "/etc/localtime";

// A server is passed directly to getaddrinfo. Do not accept service names,
// ports, URI syntax or multiple words. DNS labels use their ASCII wire form.
inline bool server_name(const char* name) {
    if (!name || !*name)
        return false;
    unsigned char address[16];
    if (strchr(name, ':'))
        return inet_pton(AF_INET6, name, address) == 1;
    if (strspn(name, "0123456789.") == strlen(name))
        return inet_pton(AF_INET, name, address) == 1;
    const auto length = strlen(name);
    if (length > 253 + size_t(name[length - 1] == '.'))
        return false;
    for (const char* label = name; *label;) {
        const size_t bytes = strcspn(label, ".");
        if (!bytes || bytes > 63 || *label == '-' || label[bytes - 1] == '-')
            return false;
        for (size_t i = 0; i < bytes; ++i) {
            const unsigned c = static_cast<unsigned char>(label[i]);
            if ((c | 32) - 'a' >= 26 && c - '0' >= 10 && c != '-')
                return false;
        }
        label += bytes;
        if (*label)
            ++label;
    }
    return true;
}

// Only symbolic names within the installation's timezone database. Leave
// space in libc's selector for a leading ':' to disambiguate POSIX rules.
inline bool zone_name(const char* name) {
    if (!name || !*name || strlen(name) >= TUNIX_ZONE_BYTES - 1)
        return false;
    bool start = true;
    for (; *name; ++name) {
        const unsigned c = static_cast<unsigned char>(*name);
        if (c == '/') {
            if (start)
                return false;
            start = true;
        } else {
            if ((c | 32) - 'a' >= 26 && c - '0' >= 10 && c != '-' && c != '_' && c != '+')
                return false;
            start = false;
        }
    }
    return !start;
}

// The caller owns a NUL-terminated scratch buffer. Parse only the two
// documented keys, with optional final newline and no hidden suffixes.
inline int parse_preferences(tunix_time_settings& out, char* text) {
    bool format = false, server = false;
    for (char* at = text; *at;) {
        char* next = strchr(at, '\n');
        if (next)
            *next++ = 0;
        if (!format && (!strcmp(at, "format=12") || !strcmp(at, "format=24"))) {
            out.hours = at[7] == '1' ? 12 : 24;
            format = true;
        } else if (!server && !strncmp(at, "server=", 7) && server_name(at + 7)) {
            memset(out.server, 0, sizeof(out.server));
            strcpy(out.server, at + 7);
            server = true;
        } else {
            return EINVAL;
        }
        if (!next)
            break;
        at = next;
    }
    return 0;
}

/** Read the two public preferences from one opened generation. Missing files
 * retain the normal console defaults. Reject duplicates and unknown keys
 * before an editor can silently discard them. */
inline int read_preferences(tunix_time_settings& out, const char* path = TUNIX_TIME_CONFIG) {
    strcpy(out.server, TUNIX_DEFAULT_NTP);
    out.hours = 24;
    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : errno;
    struct stat st{};
    int error = fstat(fd, &st) ? errno : 0;
    if (!error && (!S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022)))
        error = EPERM;
    char text[sizeof("format=24\nserver=\n") + TUNIX_NTP_BYTES]{};
    size_t used = 0;
    while (!error && used < sizeof(text)) {
        const auto got = read(fd, text + used, sizeof(text) - used);
        if (got > 0)
            used += got;
        else if (!got)
            break;
        else if (errno != EINTR)
            error = errno;
    }
    close(fd);
    if (error)
        return error;
    if (used == sizeof(text) || memchr(text, 0, used))
        return EINVAL;
    return parse_preferences(out, text);
}
} // namespace tunix::time_config
