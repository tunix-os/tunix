#pragma once
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Native bidirectional record transport. Records are 1..4096 bytes; short
 * receive buffers return EMSGSIZE without consuming the record. */
int tunix_channel_pair(int descriptors[2], int flags);
#ifdef __cplusplus
}
#endif
