// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <unistd.h>

// Only in the disposable tpkg fixture. Drop all root identities before
// opening the installed catalog or exercising the untrusted execution path.
int main(int argc, char** argv) {
    if (argc < 2 || setgroups(0, nullptr) || setgid(1001) || setuid(1001) || !setuid(0))
        return 125;
    execv("/usr/bin/linux-run", argv);
    return 127;
}
