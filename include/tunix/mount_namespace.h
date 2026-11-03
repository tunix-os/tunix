#pragma once
#include <stdint.h>

/* Native descriptor authority. These operations are not POSIX mount APIs.
 * A handle captures namespace/root/cwd, not credentials or a filesystem copy.
 * Normal FD duplication preserves rights; NARROW creates a smaller capability.
 * Handles are mandatory CLOEXEC; the selected namespace itself survives exec.
 */
enum tunix_namespace_operation {
    TU_NS_OPEN = 0,
    TU_NS_CLONE = 1,
    TU_NS_ENTER = 2,
    TU_NS_QUERY = 3,
    TU_NS_NARROW = 4,
    TU_NS_COMPAT = 5
};

enum {
    TU_NS_CURRENT = -1,
    TU_NS_INSPECT = 1,
    TU_NS_COPY = 2,
    TU_NS_JOIN = 4,
    TU_NS_RIGHTS = 7,
    TU_NS_ISOLATE = 1
};

struct tunix_namespace_info {
    uint32_t version, bytes;
    uint64_t identity;
    uint32_t rights, reserved;
};

#ifdef __cplusplus
extern "C" {
#endif
int tunix_namespace_open(unsigned rights);
int tunix_namespace_clone(int source, unsigned flags);
int tunix_namespace_enter(int handle);
int tunix_namespace_query(int handle, struct tunix_namespace_info*);
int tunix_namespace_narrow(int handle, unsigned rights);
#ifdef __cplusplus
}
#endif
