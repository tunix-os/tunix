#pragma once
#include <tunix.h>
#include <alloca.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define MB_CUR_MAX 1

#ifdef __cplusplus
extern "C" {
#endif
/** Kernel-backed, fork-safe cryptographic randomness; no userspace secret cache. */
uint32_t arc4random(void);
void arc4random_buf(void*, size_t);
uint32_t arc4random_uniform(uint32_t);
void abort(void) __attribute__((noreturn));
void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
void qsort_r(void*, size_t, size_t, int (*)(const void*, const void*, void*), void*);
void* bsearch(const void*, const void*, size_t, size_t, int (*)(const void*, const void*));
char* getenv(const char*);
char* secure_getenv(const char*);
int setenv(const char*, const char*, int);
int unsetenv(const char*);
int putenv(char*);
int clearenv(void);
float strtof(const char*, char**);
double strtod(const char*, char**);
long double strtold(const char*, char**);
double atof(const char*);
long strtol(const char*, char**, int);
unsigned long strtoul(const char*, char**, int);
long long strtoll(const char*, char**, int);
unsigned long long strtoull(const char*, char**, int);
int atoi(const char*);
int abs(int);
long labs(long);
long long llabs(long long);
long atol(const char*);
long long atoll(const char*);
int mkstemp(char*);
/** Resolve through the current namespace; NULL output requests malloc storage. */
char* realpath(const char*, char*);
void* malloc(size_t);
void* calloc(size_t, size_t);
void* realloc(void*, size_t);
void* reallocarray(void*, size_t, size_t);
void free(void*);
void* aligned_alloc(size_t, size_t);
int posix_memalign(void**, size_t, size_t);
/** Borrowed basename of argv[0]; immutable until explicitly changed by the caller. */
const char* getprogname(void);
void setprogname(const char*);
int mblen(const char*, size_t);
int mbtowc(wchar_t*, const char*, size_t);
int wctomb(char*, wchar_t);
size_t mbstowcs(wchar_t*, const char*, size_t);
size_t wcstombs(char*, const wchar_t*, size_t);
#ifdef __cplusplus
}
#endif
