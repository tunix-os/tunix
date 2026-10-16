#pragma once
#include <tunix/abi.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Native, additive descriptor restrictions. These do not restrict global path
 * access or revoke admitted operations, duplicates, or existing mappings. */
int tunix_fd_rights_get(int fd, uint64_t* rights);
int tunix_fd_rights_limit(int fd, uint64_t rights);
int tunix_cap_enter(void);
int tunix_cap_getmode(uint32_t* mode);
int tunix_device_rights_get(uint64_t* rights);
int tunix_device_rights_limit(uint64_t rights);

#ifdef __cplusplus
}
#endif
