// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/display_console.h>
#include <tunix/display_metadata.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {
bool dimension(const char*& text, uint32_t& value) {
    for (; *text >= '0' && *text <= '9'; ++text) {
        const auto digit = unsigned(*text - '0');
        if (value > (UINT32_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    return value != 0;
}

int timings(int fd, bool set, uint32_t index) {
    tunix_display_timing_control control{TU_DISPLAY_TIMING_QUERY, index, {}};
    do {
        if (ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &control))
            return -1;
        const auto& mode = control.record;
        if (set) {
            control.operation = TU_DISPLAY_TIMING_SET;
            return ioctl(fd, TU_DISPLAY_TIMING_IOCTL, &control);
        }
        printf("%u: %ux%u", control.mode, mode.width, mode.height);
        if (mode.refresh_mhz)
            printf(" %u.%03u Hz", mode.refresh_mhz / 1000, mode.refresh_mhz % 1000);
        if (mode.flags & TU_DISPLAY_CURRENT_MODE)
            printf(" current");
        if (mode.flags & TU_DISPLAY_PREFERRED_MODE)
            printf(" preferred");
        putchar('\n');
    } while (++control.mode < control.record.modes);
    return 0;
}

}

int displayctl_main(int argc, char** argv) {
    tunix_display_console request{1, TU_DISPLAY_CONSOLE_QUERY, 0, 0, 0, 0, 0, 0};
    const bool list_modes = argc == 2 && !strcmp(argv[1], "modes");
    const bool set_mode = argc == 3 && !strcmp(argv[1], "set-mode");
    uint32_t index = 0;
    if (set_mode) {
        const char* value = argv[2];
        if (strcmp(value, "0") && (!dimension(value, index) || *value)) {
            fprintf(stderr, "displayctl: expected a mode ordinal\n");
            return 2;
        }
    } else if (argc == 3 && !strcmp(argv[1], "set")) {
        const char* size = argv[2];
        if (!dimension(size, request.width) || *size++ != 'x' || !dimension(size, request.height) ||
            *size) {
            fprintf(stderr, "displayctl: expected WIDTHxHEIGHT\n");
            return 2;
        }
        request.operation = TU_DISPLAY_CONSOLE_SET;
    } else if (!list_modes && argc != 1 && (argc != 2 || strcmp(argv[1], "list"))) {
        fprintf(stderr, "usage: displayctl [list | modes | set-mode INDEX | set WIDTHxHEIGHT]\n");
        return 2;
    }

    const int fd = open("/dev/tty0", O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        perror("displayctl: /dev/tty0");
        return 1;
    }
    const int status = list_modes || set_mode ? timings(fd, set_mode, index)
                                              : ioctl(fd, TU_DISPLAY_CONSOLE_IOCTL, &request);
    const int error = errno;
    close(fd);
    if (status < 0) {
        errno = error;
        perror("displayctl");
        return 1;
    }
    if (!list_modes && !set_mode && request.operation == TU_DISPLAY_CONSOLE_QUERY) {
        printf("scanout %u: %ux%u (%u columns x %u rows)\n", request.connector, request.width,
               request.height, request.column, request.row);
        if (request.flexible)
            puts("Pixel dimensions are validated by the driver when requested.");
    }
    return 0;
}
