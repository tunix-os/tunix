// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/cap_profile.h>
#include <unistd.h>
#include <tunix/compatibility.h>
#include <tunix/mount_namespace.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        dprintf(2, "usage: compat-run command [arguments...]\n");
        return 2;
    }
    int scope = TU_CAP_PROFILE_SCOPE;
    if (!geteuid()) {
        if (const char* value = getenv("TUNIX_COMPAT_FD")) {
            char* end = nullptr;
            const long fd = strtol(value, &end, 10);
            if (!*value || *end || fd < 0 || fd > INT_MAX) {
                dprintf(2, "compat-run: invalid TUNIX_COMPAT_FD\n");
                return 1;
            }
            scope = int(fd);
        }
    }
    const int view = tunix_namespace_compat(int(scope));
    if (view < 0 || tunix_namespace_enter(view)) {
        dprintf(2, "compat-run: namespace setup failed errno=%d\n", errno);
        if (view >= 0)
            close(view);
        return 1;
    }
    close(view);
    execvp(argv[1], argv + 1);
    dprintf(2, "compat-run: exec %s failed errno=%d\n", argv[1], errno);
    return 127;
}
