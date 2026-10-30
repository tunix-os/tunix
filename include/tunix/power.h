#pragma once
#include <stdint.h>

/* Immediate privileged operations; no scheduling or service-manager protocol. */
enum { TU_POWER_REBOOT = 1, TU_POWER_OFF = 2 };
#ifdef __cplusplus
extern "C" {
#endif
int tunix_power(uint32_t operation);
#ifdef __cplusplus
}
#endif
