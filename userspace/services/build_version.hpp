// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdio.h>
#include <string.h>
#include <tunix_build_version.h>

namespace tunix::service {
/** Report the version embedded at link time, before entering service bootstrap. */
inline bool report_version(int argc, char* const argv[], const char* name) {
    if (argc != 2 || strcmp(argv[1], "--version"))
        return false;
    printf("%s %s\n", name, TUNIX_BUILD_VERSION);
    return true;
}
}
