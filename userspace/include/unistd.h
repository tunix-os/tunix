#pragma once
#include <tunix.h>

// ABI conversion units, independent of scheduler tick frequency.
#define _SC_CLK_TCK 1

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#ifdef __cplusplus
extern "C" {
#endif
long sysconf(int name);
extern char** environ;
int execv(const char*, char* const[]);
int execvp(const char*, char* const[]);
extern char* optarg;
extern int optind, opterr, optopt;
int getopt(int, char* const[], const char*);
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
