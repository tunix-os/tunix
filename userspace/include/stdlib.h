#pragma once
#include <tunix.h>

#ifdef __cplusplus
extern "C" {
#endif
long strtol(const char*, char**, int);
unsigned long strtoul(const char*, char**, int);
long long strtoll(const char*, char**, int);
unsigned long long strtoull(const char*, char**, int);
int atoi(const char*);
long atol(const char*);
long long atoll(const char*);
void* malloc(size_t);
void* calloc(size_t, size_t);
void* realloc(void*, size_t);
void* reallocarray(void*, size_t, size_t);
void free(void*);
void* aligned_alloc(size_t, size_t);
int posix_memalign(void**, size_t, size_t);
#ifdef __cplusplus
}
#endif
