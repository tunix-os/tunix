#pragma once
#include <stdint.h>

namespace service::users::home {
/** Bounded preparation of a still-private root-owned home. Callers retain the
 * parent and pending-home record; top-directory ownership is published last.
 * Only regular files, directories and literal symlinks are copied. */
int populate(int destination, int skeleton, uint32_t owner);
int transfer(int destination, uint32_t owner, uint32_t uid, uint32_t gid);
int discard(int destination, uint32_t owner);
}
