#include <tunix/resolver.h>
#include <errno.h>

extern "C" int tunix_resolve_start(const tunix_resolve_query*) {
    errno = ENETUNREACH;
    return -1;
}
