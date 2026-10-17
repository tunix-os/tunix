#pragma once
#include <stdint.h>
#define PRId64 "ld"
#define PRIi64 "li"
#define PRIu64 "lu"
#define PRIo64 "lo"
#define PRIx64 "lx"
#define PRIX64 "lX"
#define PRIdMAX PRId64
#define PRIiMAX PRIi64
#define PRIuMAX PRIu64
#define PRIoMAX PRIo64
#define PRIxMAX PRIx64
#define PRIXMAX PRIX64
#define PRIdPTR PRId64
#define PRIiPTR PRIi64
#define PRIuPTR PRIu64
#define PRIoPTR PRIo64
#define PRIxPTR PRIx64
#define PRIXPTR PRIX64

typedef struct {
    intmax_t quot, rem;
} imaxdiv_t;
#ifdef __cplusplus
extern "C" {
#endif
intmax_t strtoimax(const char*, char**, int);
uintmax_t strtoumax(const char*, char**, int);
imaxdiv_t imaxdiv(intmax_t, intmax_t);
#ifdef __cplusplus
}
#endif
