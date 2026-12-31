// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#define IF_NAMESIZE 16
#define IFNAMSIZ IF_NAMESIZE

/* Interface attributes reported by getifaddrs(). */
#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK 0x8

#ifdef __cplusplus
extern "C" {
#endif
unsigned int if_nametoindex(const char*);
char* if_indextoname(unsigned int, char*);
#ifdef __cplusplus
}
#endif
