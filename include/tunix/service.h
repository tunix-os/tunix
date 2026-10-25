#pragma once
#include <stdint.h>

/* Kernel-controlled role instances, separate from private IPC service scopes.
 * START chooses a compiled launch entry: no caller argv/env/FD or image inputs.
 * It returns a child PID for ordinary waitpid. SELF returns only the caller's
 * active role; a numeric role is not transferable authority. */
enum tunix_service_role_id { TU_ROLE_NONE = 0, TU_ROLE_INIT = 1, TU_ROLE_EDU = 2 };

enum tunix_service_operation {
    TU_SERVICE_SELF = 0,
    TU_SERVICE_START = 1,
    TU_SERVICE_START_DEVICE = 2
};

/* Output only. Descriptor numbers are tentative until successful return. The
 * scope can connect to this instance's "edu" endpoint but cannot publish names.
 * Closing stop requests shutdown; ready supplies one byte after activation. */
struct tunix_service_launch {
    int32_t pid, scope, stop, ready;
    uint32_t uid, reserved;
    uint64_t instance;
};
#ifdef __cplusplus
static_assert(sizeof(tunix_service_launch) == 32);
extern "C" {
#endif
int tunix_service_role(void);
int tunix_service_start(uint32_t role);
int tunix_service_start_device(uint32_t role, struct tunix_service_launch* result);
#ifdef __cplusplus
}
#endif
