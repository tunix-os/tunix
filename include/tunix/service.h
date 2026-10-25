#pragma once
#include <stdint.h>

/* Kernel-controlled role instances, separate from private IPC service scopes.
 * START chooses a compiled launch entry: no caller argv/env/FD or image inputs.
 * It returns a child PID for ordinary waitpid. SELF returns only the caller's
 * active role; a numeric role is not transferable authority. */
enum tunix_service_role_id { TU_ROLE_NONE = 0, TU_ROLE_INIT = 1, TU_ROLE_EDU = 2 };
enum tunix_service_operation { TU_SERVICE_SELF = 0, TU_SERVICE_START = 1 };
#ifdef __cplusplus
extern "C" {
#endif
int tunix_service_role(void);
int tunix_service_start(uint32_t role);
#ifdef __cplusplus
}
#endif
