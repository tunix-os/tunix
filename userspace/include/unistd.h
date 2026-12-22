// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

// ABI conversion units, independent of scheduler tick frequency.
#define _CS_PATH 1
#define _SC_CLK_TCK 1
#define _SC_PAGESIZE 2
#define _SC_PAGE_SIZE _SC_PAGESIZE
#define _SC_OPEN_MAX 3
#define _SC_NGROUPS_MAX 4
#define _SC_VERSION 5
#define _SC_JOB_CONTROL 6
#define _SC_SAVED_IDS 7
#define _SC_ARG_MAX 8
#define _SC_SYMLOOP_MAX 9
#define _SC_THREAD_KEYS_MAX 10
#define _SC_IOV_MAX 11
#define _SC_NPROCESSORS_CONF 12
#define _SC_NPROCESSORS_ONLN 13
// Managed RAM and immediately free physical frames, in _SC_PAGESIZE units.
// Available pages are an observation, not a reservation or reclaim forecast.
#define _SC_PHYS_PAGES 14
#define _SC_AVPHYS_PAGES 15
#define _SC_HOST_NAME_MAX 16
#define _SC_ASYNCHRONOUS_IO 17
#define _SC_AIO_MAX 18
#define _SC_AIO_LISTIO_MAX 19
#define _SC_AIO_PRIO_DELTA_MAX 20
#define _SC_PRIORITY_SCHEDULING 21
#define _SC_THREAD_PRIORITY_SCHEDULING 22
#define _SC_THREAD_PRIO_PROTECT 23
#define _SC_THREAD_ROBUST_PRIO_PROTECT 24
#define _SC_THREAD_PRIO_INHERIT 25
#define _SC_THREAD_ROBUST_PRIO_INHERIT 26
#define _SC_THREAD_ATTR_STACKSIZE 27
#define _SC_THREAD_ATTR_STACKADDR 28
#define _SC_GETPW_R_SIZE_MAX 29
#define _SC_GETGR_R_SIZE_MAX 30
#define _POSIX_THREAD_ATTR_STACKSIZE 200809L
#define _POSIX_THREAD_ATTR_STACKADDR 200809L
#define _POSIX_ASYNCHRONOUS_IO 0
#define _POSIX_PRIORITY_SCHEDULING 0
#define _POSIX_THREAD_PRIORITY_SCHEDULING 0
#define _POSIX_THREAD_PRIO_PROTECT 0
#define _POSIX_THREAD_ROBUST_PRIO_PROTECT 0
#define _POSIX_THREAD_PRIO_INHERIT 0
#define _POSIX_THREAD_ROBUST_PRIO_INHERIT 0
#define _POSIX_VDISABLE 0
#define _PC_NAME_MAX 1
#define _PC_PATH_MAX 2
#define _PC_NO_TRUNC 3
#define _PC_CHOWN_RESTRICTED 4
#define _PC_LINK_MAX 5
#define _PC_PIPE_BUF 6
#define _PC_SYMLINK_MAX 7

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define F_ULOCK 0
#define F_LOCK 1
#define F_TLOCK 2
#define F_TEST 3

#ifdef __cplusplus
extern "C" {
#endif
long sysconf(int name);
size_t confstr(int name, char* buffer, size_t size);
int getdtablesize(void);
/** Backend-dependent unknown limits return -1 with errno unchanged. */
long pathconf(const char*, int);
long fpathconf(int, int);
extern char** environ;
int execv(const char*, char* const[]);
int execvp(const char*, char* const[]);
/// Search the caller's PATH and install the supplied environment in the new image.
int execvpe(const char*, char* const[], char* const[]);
/// Control process-owned record locks relative to the current file offset.
int lockf(int, int, off_t);
/** Sentinel-terminated exec lists; native argument/byte limits still apply.
 * execle takes an environment vector immediately after the NULL sentinel. */
int execl(const char*, const char*, ...);
int execlp(const char*, const char*, ...);
int execle(const char*, const char*, ...);
extern char* optarg;
extern int optind, opterr, optopt;
int getopt(int, char* const[], const char*);
int access(const char*, int);
int faccessat(int, const char*, int, int);
int fexecve(int, char* const[], char* const[]);
unsigned sleep(unsigned);
/** Replace/cancel ITIMER_REAL in one syscall; remaining seconds round upward. */
unsigned alarm(unsigned);
int usleep(unsigned);
int nice(int increment);
int getpagesize(void);
int gethostname(char*, size_t);
char* ttyname(int);
char* getlogin(void);
int getlogin_r(char*, size_t);
int ttyname_r(int, char*, size_t);
#ifdef __cplusplus
}
#endif

#include <sys/random.h>
