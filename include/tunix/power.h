#pragma once
#include <stdint.h>

/* Immediate privileged operations; no scheduling or service-manager protocol. */
enum { TU_POWER_REBOOT = 1, TU_POWER_OFF = 2, TU_POWER_TAKE_BUTTON = 3 };
#ifdef __cplusplus
extern "C" {
#endif
/* TAKE_BUTTON: PID 1 only; consumes one coalesced physical press, returns 0/1.
 * It does not perform a transition; init owns the reboot policy. */
int tunix_power(uint32_t operation);
#ifdef __cplusplus
}
#endif
