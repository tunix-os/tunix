#pragma once
#ifdef __cplusplus
extern "C" {
#endif
/** Select an exact provider using a network-service connection capability.
 * Process-wide, single-threaded, denied after capability-mode entry. Fork/exec
 * retain the selection; old sockets never retarget when the selection changes. */
int tunix_network_context(int scope);
#ifdef __cplusplus
}
#endif
