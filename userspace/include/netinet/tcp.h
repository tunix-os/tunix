// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Disable Nagle aggregation for a TCP stream. No effect on retransmission ownership. */
#define TCP_NODELAY 1

/* Optional keepalive requests. Probe each transport with setsockopt. */
enum { TCP_MAXSEG = 2, TCP_KEEPIDLE = 4, TCP_KEEPINTVL = 5, TCP_KEEPCNT = 6 };
