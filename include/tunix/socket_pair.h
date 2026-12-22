// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** socketpair(AF_UNIX, SOCK_STREAM | TU_SOCK_DATA_ONLY, 0, pair).
 * Both endpoints can travel in SCM_RIGHTS because neither can ever queue
 * descriptors. sendmsg with ancillary data fails with ENOTSUP on either
 * endpoint. The restriction survives dup, fork, exec and transfer. */
#define TU_SOCK_DATA_ONLY 0x10000000
