#pragma once
#include <stddef.h>

/* Private upstream entry points; do not expose them as native public ABI. */
char* __stpcpy(char*, const char*);
char* __stpncpy(char*, const char*, size_t);
char* __strchrnul(const char*, int);
void* __memrchr(const void*, int, size_t);
void __qsort_r(void*, size_t, size_t, int (*)(const void*, const void*, void*), void*);
#define weak_alias(old, name) extern __typeof__(old) name __attribute__((weak, alias(#old)))
