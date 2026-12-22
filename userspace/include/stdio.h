// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#define __TUNIX_STDIO_H 1
#include <tunix.h>
#include <stdarg.h>

#define EOF (-1)
#define BUFSIZ 4096
#define L_ctermid 9
#define FILENAME_MAX TU_PATH_MAX
#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2

typedef struct tunix_file FILE;
typedef off_t fpos_t;
#ifdef __cplusplus
extern "C" {
#endif
char* ctermid(char*);
int vdprintf(int, const char*, va_list);
int dprintf(int, const char*, ...);
int printf(const char*, ...);
int vprintf(const char*, va_list);
int fprintf(FILE*, const char*, ...);
int vfprintf(FILE*, const char*, va_list);
int snprintf(char*, size_t, const char*, ...);
int vasprintf(char**, const char*, va_list);
int asprintf(char**, const char*, ...);
int vsnprintf(char*, size_t, const char*, va_list);
int sprintf(char*, const char*, ...);
int vsprintf(char*, const char*, va_list);
/** C/POSIX string scanning, including field widths, scansets and %m allocation.
 * Locale-sensitive conversions currently use the C/POSIX character repertoire. */
int sscanf(const char*, const char*, ...);
int vscanf(const char*, va_list);
int vsscanf(const char*, const char*, va_list);
int vfscanf(FILE*, const char*, va_list);
int fscanf(FILE*, const char*, ...);
int scanf(const char*, ...);
void perror(const char*);
extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;
/** Anonymous read/write scratch stream, removed automatically on final close. */
FILE* tmpfile(void);
/** Growable, seekable output in RAM. fflush/fclose publish the buffer and size;
 * after fclose the caller frees the buffer. No file descriptor or IPC is used. */
FILE* open_memstream(char**, size_t*);
/** Fixed-size byte stream. NULL buffer allocates private storage; caller buffers
 * are borrowed through fclose. Reads include NUL bytes. Writes never grow it. */
FILE* fmemopen(void*, size_t, const char*);
FILE* fopen(const char*, const char*);
FILE* freopen(const char*, const char*, FILE*);
FILE* fdopen(int, const char*);
/** One-way /bin/sh pipeline. Modes are r/w, optionally followed by e for
 * close-on-exec. Use pclose to close and reap; its result is a wait status. */
FILE* popen(const char*, const char*);
int pclose(FILE*);
int fclose(FILE*);
int fflush(FILE*);
size_t fread(void*, size_t, size_t, FILE*);
size_t fwrite(const void*, size_t, size_t, FILE*);
int fgetc(FILE*);
int getc(FILE*);
int getchar(void);
int fputc(int, FILE*);
int putc(int, FILE*);
int putchar(int);
char* fgets(char*, int, FILE*);
int fputs(const char*, FILE*);
int puts(const char*);
int ungetc(int, FILE*);
int feof(FILE*);
int ferror(FILE*);
void clearerr(FILE*);
int fileno(FILE*);
int setvbuf(FILE*, char*, int, size_t);
void setbuf(FILE*, char*);
int fseek(FILE*, long, int);
int fseeko(FILE*, off_t, int);
long ftell(FILE*);
off_t ftello(FILE*);
int fgetpos(FILE*, fpos_t*);
int fsetpos(FILE*, const fpos_t*);
void rewind(FILE*);
ssize_t getdelim(char**, size_t*, int, FILE*);
ssize_t getline(char**, size_t*, FILE*);
/** Recursive stream ownership. Unlock on the acquiring thread; callers must
 * order explicit locks consistently when acquiring several streams. Explicit
 * input ownership requires the caller to flush prompts before reading. */
void flockfile(FILE*);
int ftrylockfile(FILE*);
void funlockfile(FILE*);
int getc_unlocked(FILE*);
int getchar_unlocked(void);
int putc_unlocked(int, FILE*);
int putchar_unlocked(int);
int feof_unlocked(FILE*);
int ferror_unlocked(FILE*);
void clearerr_unlocked(FILE*);
int fileno_unlocked(FILE*);
#ifdef __cplusplus
}
#endif
