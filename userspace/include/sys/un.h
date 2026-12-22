// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/socket.h>

struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[TU_UNIX_PATH_MAX];
};
