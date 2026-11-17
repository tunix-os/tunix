#pragma once
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif
int __tunix_scan_stream(void*, int (*)(void*), void (*)(void*, int), const char*, va_list);
long double __tunix_strtox(const char*, char**, int);
#ifdef __cplusplus
}
#endif
