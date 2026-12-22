// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <locale.h>
#if defined(_GNU_SOURCE) || defined(_DEFAULT_SOURCE)
#include <strings.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif
/** Clear bytes even when subsequent ordinary reads are optimized away. */
void explicit_bzero(void*, size_t);
char* strerror(int);
char* strerror_l(int, locale_t);
char* strsignal(int);
/** POSIX integer-returning form; never the GNU pointer-returning variant. */
int strerror_r(int, char*, size_t);
/** GNU extension: memcpy semantics, returning destination + count. */
void* mempcpy(void*, const void*, size_t);
void* memccpy(void*, const void*, int, size_t);
void* memmem(const void*, size_t, const void*, size_t);
size_t strlcpy(char*, const char*, size_t);
size_t strlcat(char*, const char*, size_t);
int strcoll(const char*, const char*);
size_t strxfrm(char*, const char*, size_t);
int strcoll_l(const char*, const char*, locale_t);
size_t strxfrm_l(char*, const char*, size_t, locale_t);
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
char* strtok(char*, const char*);
#ifdef __cplusplus
}
#endif
