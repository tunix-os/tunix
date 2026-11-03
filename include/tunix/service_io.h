#pragma once
#include <stdint.h>

/** Kernel-owned binding authority. Peer-writable protocol pages never supply
 * trusted client pointers. Layout is shared by the first direct adapters. */
struct tunix_service_control_page {
    uint32_t open, waiter;
    uint64_t identity, request_address, response_address;
    uint32_t descriptor, rights, flags, reserved;
};

/** Native enrollment/wait API. Interface IDs select protocols, never authority.
 * ENROLL uses descriptor and zero identity/control/sequence; WAIT/KICK use the
 * returned interface/identity, descriptor=-1 and control=0. RELEASE uses the same
 * fields with sequence=0 and retires only this process-owned binding, not its FD. All reserved fields
 * and flags must be zero. Only the kernel publishes addresses in ENROLL output. */
enum { TU_BINDING_ENROLL, TU_BINDING_WAIT, TU_BINDING_KICK, TU_BINDING_RELEASE };

enum { TU_INTERFACE_TERMINAL = 1, TU_INTERFACE_STREAM = 2 };

struct tunix_service_binding {
    uint32_t version, bytes, interface, flags;
    int32_t descriptor;
    uint32_t reserved;
    uint64_t identity, control;
    uint32_t sequence, reserved2;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_service_binding) == 48);
extern "C" {
#endif
long tunix_service_binding_control(unsigned operation, struct tunix_service_binding*);
#ifdef __cplusplus
}
#endif
