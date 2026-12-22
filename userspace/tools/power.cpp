// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/power.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

extern "C" int main(int argc, char** argv) {
    const char* name = argv[0];
    for (const char* at = name; *at; ++at)
        if (*at == '/')
            name = at + 1;
    const bool reboot = !strcmp(name, "reboot");
    if (argc != 1 || (!reboot && strcmp(name, "shutdown") && strcmp(name, "poweroff"))) {
        fprintf(stderr, "usage: reboot | shutdown (no options)\n");
        return 2;
    }
    if (tunix_power(reboot ? TU_POWER_REBOOT : TU_POWER_OFF)) {
        fprintf(stderr, "%s: %s\n", name, strerror(errno));
        return 1;
    }
    return 0; // PID 1 owns the asynchronous transition.
}
