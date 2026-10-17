#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void bcopy(const void*, void*, size_t);
void bzero(void*, size_t);
int strcasecmp(const char*, const char*);
int strncasecmp(const char*, const char*, size_t);
#ifdef __cplusplus
}
#endif
