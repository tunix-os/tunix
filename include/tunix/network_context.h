// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#define TUNIX_NET_FAMILY_IPV4 1u
#define TUNIX_NET_FAMILY_IPV6 2u
#ifdef __cplusplus
extern "C" {
#endif
/** Select an exact provider using a network-service connection capability.
 * Process-wide, single-threaded, denied after capability-mode entry. Fork/exec
 * retain the selection; old sockets never retarget when the selection changes. */
int tunix_network_context(int scope);
/** Observe configured non-loopback families in the selected context, including
 * in capability mode. An empty or retired context has no configured families. */
int tunix_network_families(void);
#ifdef __cplusplus
}
#endif
