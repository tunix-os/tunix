#pragma once
#include <stddef.h>

/* Tunix private auxiliary tag. Entry implements v1: return uncopied bytes,
 * never errno. A failure may have modified a prefix; overlap is unsupported. */
#define TU_AT_CHECKED_COPY_V1 0x54550002UL
#ifdef __cplusplus
extern "C" {
#endif
size_t tunix_copy_checked(void* destination, const void* source, size_t bytes);
#ifdef __cplusplus
}
#endif
