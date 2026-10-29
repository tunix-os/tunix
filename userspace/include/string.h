#pragma once
#include <tunix.h>

#ifdef __cplusplus
extern "C" {
#endif
char* strerror(int);
int strcoll(const char*, const char*);
size_t strxfrm(char*, const char*, size_t);
int memcmp(const void*, const void*, size_t);
void* memchr(const void*, int, size_t);
void* memrchr(const void*, int, size_t);
int strcmp(const char*, const char*);
int strncmp(const char*, const char*, size_t);
char* strsep(char**, const char*);
char* strcasestr(const char*, const char*);
char* strtok_r(char*, const char*, char**);
char* strdup(const char*);
char* strndup(const char*, size_t);
char* strcpy(char*, const char*);
char* stpcpy(char*, const char*);
char* strncpy(char*, const char*, size_t);
char* stpncpy(char*, const char*, size_t);
char* strcat(char*, const char*);
char* strncat(char*, const char*, size_t);
char* strchr(const char*, int);
char* strchrnul(const char*, int);
char* strrchr(const char*, int);
size_t strnlen(const char*, size_t);
size_t strspn(const char*, const char*);
size_t strcspn(const char*, const char*);
char* strpbrk(const char*, const char*);
char* strstr(const char*, const char*);
#ifdef __cplusplus
}
#endif
