#pragma once
#include "../format/format_math.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>

#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define isnan(x) __builtin_isnan(x)
#define fabsl(x) __builtin_fabsl(x)
#define copysignl(x, y) __builtin_copysignl(x, y)
#define scalbn __tunix_format_scalbn
#define scalbnl __tunix_scan_scalbnl
#define fmodl __tunix_scan_fmodl
long double __tunix_scan_scalbnl(long double, int);
long double __tunix_scan_fmodl(long double, long double);

typedef struct {
    const unsigned char* text;
    size_t position, origin;
    int nul;
} FILE;

/* Match musl's string pseudo-stream: NUL is a consumed character, then pushed
 * back by the scanner. Never dereference beyond it, including malformed input. */
static inline int shgetc(FILE* input) {
    if (input->nul)
        return 0;
    const int c = input->text[input->position++];
    input->nul = !c;
    return c;
}

static inline void shunget(FILE* input) {
    if (input->position)
        --input->position;
    input->nul = 0;
}

static inline void shlim(FILE* input, int limit) {
    (void)limit; /* This adapter is only for unlimited string conversions. */
    input->origin = input->position;
}

long double __tunix_floatscan(FILE*, int, int);
