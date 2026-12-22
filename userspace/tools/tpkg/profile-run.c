// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <stdio.h>
#include <tunix.h>
#include <tunix/cap_profile.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        fputs("usage: profile-run NAME\n", stderr);
        return 2;
    }
    long result = tunix_syscall6(TU_CAP_PROFILE, TU_CAP_RUN, (uintptr_t)argv[1], 0, 0, 0, 0);
    errno = (int)-result;
    perror("profile-run");
    return 1;
}
