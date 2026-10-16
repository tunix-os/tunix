#pragma once
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Native bidirectional record transport. Records are 1..4096 bytes; short
 * receive buffers return EMSGSIZE without consuming the record. */
int tunix_channel_pair(int descriptors[2], int flags);
/* Native capability-scoped discovery, independent of filesystem paths. */
/* Fixed-size, page-aligned shared storage. No executable mappings. */
int tunix_shm_create(size_t bytes, int flags);
int tunix_shm_add_seals(int descriptor, unsigned seals);
int tunix_shm_get_seals(int descriptor);
int tunix_service_scope(int flags);
int tunix_service_listen(int scope, const char* name, int type, unsigned backlog);
int tunix_service_connect(int scope, const char* name, int flags);
int tunix_service_accept(int listener, int flags);
#ifdef __cplusplus
}
#endif
