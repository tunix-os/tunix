#pragma once
#include <tunix.h>

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#ifdef __cplusplus
extern "C" {
#endif
extern char** environ;
int access(const char*, int);
int faccessat(int, const char*, int, int);
unsigned sleep(unsigned);
int usleep(unsigned);
int getpagesize(void);
char* ttyname(int);
int ttyname_r(int, char*, size_t);
#ifdef __cplusplus
}
#endif
