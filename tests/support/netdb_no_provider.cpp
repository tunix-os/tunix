// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/resolver.h>
#include <tunix/network_context.h>
#include <errno.h>

extern "C" int tunix_resolve_start(const tunix_resolve_query*) {
    errno = ENETUNREACH;
    return -1;
}

extern "C" int tunix_network_families() {
    return 0;
}
