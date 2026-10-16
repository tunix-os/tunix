#pragma once
#include <tunix/abi.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Native, additive descriptor restrictions. These do not restrict global path
 * access or revoke admitted operations, duplicates, or existing mappings. */
int tunix_fd_rights_get(int fd, uint64_t* rights);
int tunix_fd_rights_limit(int fd, uint64_t rights);

#ifdef __cplusplus
}
#endif
